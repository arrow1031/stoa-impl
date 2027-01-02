# 27 个能力位：宣称 vs 实测（工单 #17 的落地面）

> 这张表由 `verify/capability_bits.py` 的 `--md` 生成，并由同一个脚本逐行核对
> （`python verify/capability_bits.py`）。**改位不改表、或改表不改证据，门禁红。**

## 口径（人类 2026-12-09 03:03）

> 能力位不设专门的门槛，唯一的门槛只有**可用性和易用性**（能用，好用，很模糊也很清晰）。

落地成两条机械判据：

1. **位与实际必须一致**：位说有 ⇒ 真能用（且有一条**能红**的行为证据）；位说没有 ⇒ **不许**有对外面
   （有对外面 = 调用者把「支持」读成「不支持」，走错分支）；
2. **能用就宣称，宣称就要能用**：有实现没位 ⇒ 补位（低报）；有位没实现 ⇒ 撤位或补实现（高报）。

不搞「每位必须跑一遍实测」的仪式：**拿得到证据的位给结论，拿不到证据的位标「未验证」并写清为什么** ——
这比假装验证过好。

## 表（27 位逐位）

`改前` = 2026-12-09 O0 普查时的读数（`impl_caps=0x01819A03`）；`现` = 本票处置后的读数；
现算掩码 = **`0x07C0DA03`**（12 位：bit 0/1/9/11/12/14/15/21/22/23/24/26）。
证据列里的「文件 :: 字面量」是可**机械复核**的锚点：那条断言被删掉，`capability_bits` 立刻红。

| bit | 能力位 | 改前 | 现 | 结论 | 证据（能红） | 说明 |
|---|---|---|---|---|---|---|
| 0 | STFS_CAP_SNAPSHOTS | 1 | 1 | 能用 | 40-元数据引擎/test/test_main.c :: test_ac40_8_snapshot_no_data_copy | 快照建/删/列全装配（snapshot_create/destroy/list） |
| 1 | STFS_CAP_SUBVOLUMES | 1 | 1 | 能用 | 40-元数据引擎/test/test_main.c :: test_b4_snapshot_subvol_readback | 子卷建/删/列全装配（subvol_create/destroy/list） |
| 2 | STFS_CAP_COMPRESSION | 0 | 0 | 不能用 | — | 零引擎：只在属性位/注释里出现 |
| 3 | STFS_CAP_ENCRYPTION | 0 | 0 | 不能用 | — | 零引擎（同上） |
| 4 | STFS_CAP_DEDUP | 0 | 0 | 不能用 | — | 只有属性位定义，无去重引擎 |
| 5 | STFS_CAP_RAID | 0 | 0 | 不能用 | — | 明确不做（FEATURES.md：交给存储栈下层） |
| 6 | STFS_CAP_NAND_CACHE | 0 | 0 | 不能用 | — | 二期冻结；ledger.c 显式清除 |
| 7 | STFS_CAP_RAID_PARITY | 0 | 0 | 不能用 | — | 同 RAID：零实现 |
| 8 | STFS_CAP_BOOT | 0 | 0 | 不能用 | — | B0 引导驱动未实现；ledger.c 显式清除 |
| 9 | STFS_CAP_SAFEPATH | 1 | 1 | 能用 | 20-兼容层与安全路径/test/test_main.c :: stfs_sp_get_safepath_v1(&v) == STFS_OK | safepath 子表 7 成员全装配（包 20） |
| 10 | STFS_CAP_SSD_SEMANTIC_PLACEMENT | 0 | 0 | 不能用 | — | place_hint 是如实 -4 的桩（桩不是面：它明确拒绝） |
| 11 | STFS_CAP_DEVICE_HEALTH_MONITOR | 1 | 1 | 能用 | 40-元数据引擎/test/test_main.c :: stfs_meta_device_health(vol, &dh) == STFS_OK | device_health 已装配；**读数是否设备真值未验**（装配通了≠设备数据真） |
| 12 | STFS_CAP_BAD_SECTOR_BITMAP | 1 | 1 | 能用 | 30-存储抽象层/test/test_main.c :: r.bad_sector_reported >= 1u | 位图本体在 30；bad_sector_report 已装配 |
| 13 | STFS_CAP_CROSSFILE_REGION | 0 | 0 | 不能用 | 60-跨文件区/test/test_window.c :: AC-60.12 PASS | **仅测试可用**（撤位，判据 H 机械钉住）：60 的引擎有 AC 测试锚点（test_window.c：AC-60.12 PASS），但**产品路径零调用** ⇒ 产品上不可达，位=0 不宣称。判据 H 扫产品包 *.c/*.h：出现 60 公开符号（stfs_xf_ / stfs_crossfile.h）即红——谁把 60 接进产品路径，要么补位 + 能红的产品路径用例，要么撤回接线；测试树与接线台（tools/vm/uefi_wiring.c）不算 |
| 14 | STFS_CAP_PROGRAM_FOLDERS | 0 | 1 | 能用 | 40-元数据引擎/test/test_main.c :: cap14： | **标记面**：置/清目录项 PROG 标志 + 属性槽，dir_enum 读回；90 的自动检测/程序区放置**未接线**，不在本位承诺内（VOLATTR 探测面仍恒 0，见文末缺口） |
| 15 | STFS_CAP_DEFERRED_EVENT_LOG | 1 | 1 | 能用 | 40-元数据引擎/test/test_main.c :: test_event_faces | event_drain/event_ack 已装配 |
| 16 | STFS_CAP_SNAPSHOT_CLONE | 1 | 0 | 不能用 | — | F1.1a 撤位：COW 克隆如实拒绝（本版无引用计数 = 客观不允许，STFS_ERR_NOT_SUPPORTED）；FULL 克隆可用但只覆盖一半语义 ⇒ 不宣称，F1.1b 引用计数落地后恢复 |
| 17 | STFS_CAP_SENDRECV | 0 | 0 | 不能用 | — | 4 个 send/recv 成员是如实 -4 的桩 |
| 18 | STFS_CAP_QUOTA | 0 | 0 | 不能用 | — | 语义未定（quota.c:8-46 列 6 条缺口）；quota_get/set 已为 40 直接别名（WIRED）但消费者 0 |
| 19 | STFS_CAP_CIFS_SEMANTICS | 0 | 0 | 不能用 | — | A0 全包零实现 |
| 20 | STFS_CAP_POSIX_SEMANTICS | 0 | 0 | 不能用 | — | 零实现 |
| 21 | STFS_CAP_CASE_INSENSITIVE | 0 | 1 | 能用 | 40-元数据引擎/test/test_main.c :: test_casefold_unicode | D5（task-32）：Unicode 15.0.0 Simple Case Folding（CaseFolding.txt C+S 1:1 码点映射；ß≠ss / İ≠i / 全角≠ASCII 为明确边界）；ASCII 与非 ASCII 名大小写不敏感比较/哈希。落盘 name_hash 保持旧 ASCII-fold 算法（旧卷兼容）；内存目录索引用折叠哈希，查找以折叠比较为权威。用例 test_casefold_unicode：表 1454 条映射/真卷别名与冲突/旧哈希扫描/重挂载索引重建 |
| 22 | STFS_CAP_CASE_PRESERVING | 0 | 1 | 能用 | 40-元数据引擎/test/test_main.c :: cap22： | 名字按调用方给的**原始字节**存取；用例建 AbC.txt ⇒ 枚举读回逐字节相同 |
| 23 | STFS_CAP_INTEGRITY_CHECKSUMS | 1 | 1 | 能用 | 30-存储抽象层/test/test_main.c :: STFS_VERIFY_CRC32C_AND_REPAIR | CRC32C 实现在 20 的 safepath_crc32c.c，30 逐簇校验 |
| 24 | STFS_CAP_DISCARD | 1 | 1 | 能用 | 30-存储抽象层/test/test_main.c :: test_s2_discard | 四入口已装配；设备不支持时降级为空操作并回报 noop_reason；**设备真值未验** |
| 25 | STFS_CAP_ADS | 0 | 0 | 不能用 | — | stream_enum/remove 是如实 -4 的桩 |
| 26 | STFS_CAP_SPARSE_FILES | 0 | 1 | 能用 | 40-元数据引擎/test/test_main.c :: sparse：alloc_bytes = 0（洞不占簇） | write(sparse=1) 的全零块不占簇（判零粒度=块/4072 B）：段表记洞段、读回 0、alloc 只算数据簇；2026-12-15 引擎落地；task-166 接线产品消费者：tools stfs_use --sparse（宿主实跑：全零 put alloc=0、读回全 0）、linux-driver write_iter opts.sparse=1、Windows FSCTL_SET_SPARSE/FILE_ATTRIBUTE_SPARSE_FILE→wo.sparse（两驱动静态接线；未 VM 实跑） |

位号与 `fs-api-design/stfs.h` 逐位对应（**位定义数值是 ABI，本票未动**）。

## 三处不一致的处置（改前 → 改后）

| # | 面 | 改前 | 改后 | 处置与理由 |
|---|---|---|---|---|
| 1 | `STFS_CAP_PROGRAM_FOLDERS`（bit 14） | 位=0，而 `dir_set_program_folder` 有对外面 | **位=1** | 按「二选一」选了**置位**：该函数**真能用** —— 40 的 `test_dir_program_folder()` 在真挂载卷上置位 → 读回目录项 PROG 标志 → 清除 → 再读回，全链可观察；05 也已装配到公开表。另一种做法（撤掉对外面）会删掉一个能用的 API，代价更大。**边界写清**：本位只覆盖**标记面**，90 的自动检测/程序区放置仍未接线（`stfs_prog_*` 产品路径零调用），不在宣称内。 |
| 2 | `STFS_CAP_CASE_PRESERVING`（bit 22） | 位=0，有实现、无位、无用例 | **位=1** | 名字按原始字节存取（`names.c` 的折叠只用于比较与哈希，从不改写存储的名字）。补一条能红的用例：建 `AbC.txt` ⇒ `dir_enum` 读回**逐字节**是 `AbC.txt`；谁在落盘路径上加 `tolower`，这条立刻红。 |
| 3 | `STFS_CAP_CROSSFILE_REGION`（bit 13） | 位=0，60 引擎 12/12 AC 冻结、产品路径零调用 | **位=0（不变）+ 写明「仅测试可用」** | 按「二选一」选了**撤位**：把 60 的引擎接进产品路径不是本票范围（要动 30/40 的分配与放置路径），硬接进来风险远大于收益。所以**如实不宣称**，并在 `meta.h` 的位说明与本表写明「仅测试可用」。 |

### 复核时新发现的一处（D5 后改判置位）

`STFS_CAP_CASE_INSENSITIVE`（bit 21）：O0 普查写的是「零实现」，**这条判断不对** ——
名字层**确实**折叠（`names.c` 的 `fold_eq` + 折叠哈希），创建 `abc.txt` 撞 `AbC.txt` 会报
`STFS_ERR_NAME_CONFLICT`（`dir_create` 侧早就有这条断言）。当时折叠只覆盖 ASCII A–Z，非 ASCII 名的
两套大小写并存，所以判「部分实现、位=0」。
**2026-12-31（D5/task-32）**：折叠扩到 **Unicode 15.0.0 Simple Case Folding**（CaseFolding C+S
1:1 码点映射；ß≠ss、İ≠i、全角≠ASCII 为明确边界），落盘格式与旧 `name_hash` 不变（旧卷兼容），
内存目录索引换折叠哈希，查找以折叠比较为权威；用例 `test_casefold_unicode` 覆盖全表 1454 条映射 +
真卷非 ASCII 别名/冲突/旧哈希扫描/重挂载 ⇒ **位置 1、结论「能用」**。详见 `docs/CASE_INSENSITIVE-UNICODE-2026-12-31.md`。

## 有边界事实但不宣称的位（1 个，结论已定：不能用；判据 H 机械钉住）

| bit | 位 | 边界事实 | 机械锚点 |
|---|---|---|---|
| 13 | `CROSSFILE_REGION` | **仅测试可用**：60 的引擎有 AC 测试锚点，但产品路径零调用 ⇒ 产品上不可达，位=0 不宣称 | 60-跨文件区/test/test_window.c :: AC-60.12 PASS；判据 H 扫产品包非 test 的 *.c/*.h 对 `stfs_xf_` / `stfs_crossfile.h` 零命中（测试树与 `tools/vm/uefi_wiring.c` 接线台不算产品路径） |

判据 H 把这 1 个边界位的边界写死（原来只挂在「未验证」里）：结论必须是「不能用」、边界锚点必须存在（删掉即红）、边界锚点若丢即红；「仅测试可用」只要产品路径出现 60 公开符号就红（谁接线谁补位+证据，或撤回接线）；「部分实现」与位=1 互斥。

另有两处**读数侧**的限制（结论仍是「能用」，因为位承诺的是「实现具备该能力」，
不是「设备一定给真值」）：bit 11 `DEVICE_HEALTH_MONITOR` 与 bit 24 `DISCARD` 的**装配**有证据，
但「读到的数是不是设备真值」没有独立探针 —— 已写在这两位的说明列里。

## 剩下的口径缺口（本票**没**修，如实登记）

1. **`STFS_VOLATTR_HAS_PROGRAM_FOLDERS` 恒 0**：位 14 现在说「实现支持程序文件夹」，但卷属性面上
   40 从不上报「此卷有程序文件夹」。调用者若只读 `vol_attrs`，仍会读到「没有」。这属**卷探测面**
   （`stfs_volume_info_t::vol_attrs` 的推导），不是位值，未在本票处理。
2. **`dir_set_program_folder` 的 `propagate` 参数恒 `NOT_SUPPORTED`**：`stfs.h` 有这个参数，
   实现如实拒绝（子树传播留后续批次）。已登记在 `verify/api-coverage.md`，不属位的问题。
3. ~~`CASE_INSENSITIVE` 要做成~~：D5（2026-12-31）已落地并置位；剩 `STFS_FEATURE_CASE_INSENSITIVE` / `STFS_MOUNT_CASE_INSENSITIVE` 仍是未用的契约位（挂载位与 INIT_TABLES 重号缺陷见下节）。

## 已知：挂载标志位域里的一处重号（判据 G 登记）

`stfs.h:518-519` 的 `STFS_MOUNT_INIT_TABLES` 与 `STFS_MOUNT_CASE_INSENSITIVE` **同为 `1<<6`**。
这不是「两族不共存所以无害」：两个宏在**同一个** `stfs_volume_open_options_t.flags` 字段里，
同一位两义 ⇒ 调用方按文档给 `CASE_INSENSITIVE`，05 会当成「建表」：

- 空卷可写挂载 ⇒ **意外建表写盘**（`ledger.c:2424` 只在 `tables_present == 0` 时动手，
  所以不会毁掉已建表的卷，但会把「只想大小写不敏感」变成一次元数据写入）；
- 只读挂载 ⇒ 被 `assembly.c:694` 的「只读 + 建表 = 自相矛盾」判成 `INVALID_ARG` 而**拒挂**
  （大小写不敏感 + 只读本来是最常见的一对）。

今天休眠：`STFS_MOUNT_CASE_INSENSITIVE` **全仓零使用点**（只有定义那一行）。

**为什么不改位值**：`stfs.h` 在冻结子模块 `fs-api-design`（`COORDINATION.md` §4：不可改；
tag `v1.0.1` 冻结、只许尾部追加 MINOR）。抬位要 API 仓先出 MINOR 把该位挪到 `1<<8`，
再同步子模块指针。盘上不受影响（挂载标志是**运行期入参**，落盘的是 `STFS_VOLATTR_*` 那一族），
但**已编译的旧宿主**会把 `1<<6` 当建表位 ⇒ 抬位必须与 ABI 号一起走，不能顺手改。

**闸门**：判据 G 把这条登记在 `KNOWN_DUP_BITS`（`status="defect"`，带工单号）—— 只 `WARN`
不判红，但**新**的同族重号一律判红；白名单过期（条目已不再是重号）同样判红。
摘掉这条白名单，判据 G 立刻红：`--self-test` 的负对照⑨ 就是在证这件事。

## 门禁接线

```
python verify/capability_bits.py --self-test   # 判据自检：14 个负对照都必须红 + 正对照全绿
python verify/capability_bits.py               # 正式判定：27 位逐位一致
```

两条都在 `verify/gate_all.py` 第 2 步（机械质量扫描）里，与 `api_coverage` / `header_surface` 同级。
判据覆盖 A–H 八条：位表覆盖、宣称==源码现算、位说有⇒证据能红、位说没有⇒无对外面、
结论三态且「未验证」必带原因、文档表与代码表逐行一致；H 把「部分实现 / 仅测试可用」
这类有边界事实的位钉成机械锚点（结论必须「不能用」+ 边界锚点在 + 仅测试可用须产品路径零消费）。
任何一条不成立即退出码 1。
自检按位号取行（`_row`），不再写死下标：位 26 从 0 改成 1 后，负对照④（原用 rows[26]）
曾默默变成空操作、自检 EXIT=1（2026-12-15 修复并把该对照改用仍是位=0 的 bit2）。
判据 G 另扫 `stfs.h` 里**所有**位域族（`#define` 与枚举两种风格，实测 9 族 85 位）：
**同一 flags 字段内一位两义**判红；跨族同位**不**判红（CAP / VOLATTR / FEATURE / MOUNT 是
不同的 64 位字段，bit0–12 被多族共用是正常的），只作 INFO 打印。

## 复现

```
python verify/capability_bits.py --md          # 重新生成本文的表
python 40-元数据引擎/build.py                   # 位值 + cap22/cap14 的行为证据（3654 项检查）
python 05-API装配层/build.py                    # 公开面 impl_caps 读数（4 条位断言）
```
