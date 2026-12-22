# `D0` 卷与分区管理 · 实现说明

> 规范层（**唯一权威**）：meta 仓 `StFS开发包/D0-卷与分区管理/开发包.md`
> （§1.4 纯逻辑层边界 / §4 验收清单 / §8 开工清单 / §9 实机安全红线）。
> 冻结公告：同目录 `FREEZE.md`。公共约定：`StFS开发包/10-公共约定.md` §15 / §16 / §16.5。

---

## 1. 一句话定位与边界

`D0` 是**唯一一份**分区/卷管理实现：**分区表读写**（MBR + GPT）+ **卷管理动作**
（创建 / 移除 / 空间调整）+ **块大小的实测与记录**。同一份实现同时供**工具面**与**原生面**消费。

**本批（S1 最小切片）只做"分区表读写纯逻辑层"**（开发包 §8.1 / §8.4）：

| 做 | 不做 |
| :--- | :--- |
| MBR / GPT 的**解析与生成**（含主备表与 CRC32C） | **不打开设备、不做任何 IO** |
| **显示序 ↔ 盘上序**转换（唯一实现点） | **不做块大小 ↔ 扇区换算**（归包 `20`，`§16.1`） |
| 创建 / 移除 / 空间调整的**边界判定** | 不写 `tools/` 的 `--whole-disk`（**本批已由 `tools/d0_mkfs --whole-disk` 落在工具面**，见 §9） |
| 对齐判定 + **块大小记录与报告** | **不新增错误码**（走 API 仓 MINOR 流程） |
| 全部夹具在**栈上**构造（**零动态分配**） | 不碰 `0x7F` / 随机 GUID 常量（取向待上级点头） |

**实机安全红线（死线）**：所有写入只允许发生在镜像文件、内存夹具、QEMU 客户机内部；
本包**不碰**宿主物理盘/真实卷（只读打开也算），不调用 `diskpart`/`sgdisk`/`parted`/`mkfs*`/`format`，
不安装任何驱动或服务。机器判据见 `AC-D0.26`（`build.py` 的设备路径/工具/IO 扫描）。

---

## 2. 文件清单与职责

| 文件 | 职责（唯一实现点） |
| :--- | :--- |
| `d0_guid.h` / `d0_guid.c` | **GUID 端序转换的唯一实现点**：显示序（内部/总账）↔ 盘上序（GPT 混合端序，UEFI `EFI_GUID`）。别处（含宏包装）再写一份即违规（`AC-D0.5`） |
| `d0_part_table.h` / `.c` | MBR（512 B 扇区、4 主分区、签名/长度/32 位回绕）与 GPT（主表 + 备份表 + 表头 CRC32C + 条目数组 CRC32C、主备不一致一律报错）的解析与生成；盘级判定（GPT 优先） |
| `d0_geometry.h` / `.c` | 对齐判定（块大小 + 簇大小）+ **块大小记录**（只记录与报告，**不换算**）+ GPT 固定摆位的**唯一推导点** |
| `d0_volume.h` / `.c` | 创建 / 移除 / 空间调整的边界判定（半开区间；重叠 / 越界 / 上限 / 已用空间）与空洞报告 |
| `d0_format.h` / `.c` | **格式化入口**（`AC-D0.24`）：`d0_format_layout()` 摆位（**只调**包 `20` 的布局常量与 `stfs_layout_*()` 唯一实现点，不重写任何推导）、`d0_format_volume()` 产出（卷结构落盘**委托**包 `40` 的 `stfs_meta_ledger_format()`，本包不自建盘上结构） |
| `test/`（11 个文件） | 用例；`test/test_guid.c` 是**唯一运行器**（`main`），其余文件导出 `d0_run_*()` |
| `build.py` | 六阶段构建适配器（共享库 `verify/stfs_pkg.py`）+ **D0 专属机械判据**（源码/文档扫描、编译期负对照、两条定向变异、AC 注册表自检） |
| `README.md` / `FREEZE.md` | 包说明 / 冻结公告（含"真实挂载未验，留人工""实机引导未验，留人工"） |

---

## 3. 依赖面（只读消费，**不得自建副本**）

| 依赖 | 形态 | 用途 |
| :--- | :--- | :--- |
| `stfs.h`（`fs-api-design`，tag `v1.1.0` / ABI 1.2） | `includes`（`-I`） | 错误码、`STFS_ALIGN8`、`STFS_STATIC_ASSERT`、分区标识的单一事实源 |
| `20-兼容层与安全路径/safepath.h` | `includes` | `stfs_sp_crc32c()`：**CRC32C 算法归包 20，本包不自写**（`§3`）；`stfs_sp_device_t` / `stfs_sp_placement_t` / `stfs_sp_offset_attach()`：**卷在设备内的起始偏移**与对齐判定 |
| `20-兼容层与安全路径/stfs_disk_layout.h` | `includes` | **盘上布局的唯一实现点**：主/副总账 LBA、引导文件表（主/副）LBA 的常量与 `stfs_layout_*()` 推导函数（`AC-D0.24` 只调用，不重写） |
| `20-兼容层与安全路径/safepath_crc32c.c` | `link_only`（仅测试链接） | 上者的实现（不进本包交付面） |
| `30-存储抽象层/stfs_storage_layout.h` | `includes` | `STFS_ST_SECTOR_BYTES`：**FS 扇区字节数的唯一事实源**（`AC-D0.19` 只允许引用它，不得写字面量 512） |
| `40-元数据引擎/meta.h` | `includes` | `stfs_meta_ledger_format()`：**卷结构怎么写的唯一所有者入口**（`AC-D0.24` 的产出即委托它）；`stfs_meta_ledger_load()`（宿主工具的回读证据） |

> **层级裁定（统筹 2026-09-26，已生效）**：`D0` 属**盘上格式 / 存储面**，与 `20`/`30` **平级**；
> 允许 include 它们的**公开头**，**禁止**引别包内部头（`meta_internal.h` 一类）。
> 开发包 §2.1 原文把 `STFS_ST_SECTOR_BYTES` 记在包 20 名下，**实测在包 30**
> （`30-存储抽象层/stfs_storage_layout.h:58`），已按实测执行并回写规范。

---

## 4. 盘上结构尺寸（UEFI 规范公共值，**编译期**锁定）

| 项 | 值 | 锁定位置 |
| :--- | :--- | :--- |
| GUID | 16 B | `d0_guid.h` + `test/test_static.c` |
| MBR 扇区 | 512 B | `d0_part_table.h` + `test/test_static.c` |
| MBR 条目 | 16 B | 同上 |
| GPT 表头 | 92 B | 同上 |
| GPT 条目 | 128 B | 同上 |
| GPT 条目数组最小 | 16 KiB（128 条 × 128 B） | 同上 |
| GPT 名称字段 | 72 B（36 个 UTF-16 单元） | 同上 |

> `d0_gpt_header_t`（92 B）**刻意不加** `STFS_ALIGN8`：92 不是 8 的倍数，加 8 字节对齐
> 会把 `sizeof` 抬到 96、与规范不符。它是**盘上字节容器**；`AC-D0.29` 的 8 字节对齐
> 约束对象是**跨 ABI 参数结构体**（`d0_partition_t` / `d0_gpt_table_t` / …，共 11 个）。

---

## 5. 错误码：**一律复用** `stfs.h`，本包不新增

| 情形 | 返回码 | 出处 |
| :--- | :--- | :--- |
| 空指针 / 值越界 / 已用空间大于新长度 / 末 LBA 超出 32 位域 | `STFS_ERR_INVALID_ARG` (-20) | `stfs.h` |
| 起始偏移不满足块大小或簇大小对齐 | `STFS_ERR_ALIGN_INVALID` (-27) | `stfs.h` |
| MBR/GPT 签名错、表头 CRC32C 不符、GPT `HeaderSize` 非 92 | `STFS_ERR_CORRUPT` (-6) | `stfs.h` |
| 输入长度不足（< 512 / 表头 < 92 / 条目数组不足） | `STFS_ERR_BUFFER_TOO_SMALL` (-24) | `stfs.h` |
| 条目数组 CRC32C 不符 | `STFS_ERR_INTEGRITY_UNCERTAIN` (-120) | `stfs.h` |
| GPT 签名非 `"EFI PART"`（不是 GPT 表） | `STFS_ERR_NOT_SUPPORTED` (-4) | `stfs.h` |
| 请求第 5 个 MBR 主分区 | `STFS_ERR_NOT_SUPPORTED` (-4) | `stfs.h` |
| 备份表缺失（**不静默用主表**） | `STFS_ERR_NOT_FOUND` (-40) | `stfs.h` |
| 主/备表不一致（**不静默选边**，`D0_ERR_BACKUP_MISMATCH`） | `STFS_ERR_RECOVERY_REQUIRED` (-102) | `stfs.h` |
| 新建分区与既有分区重叠 / 扩分区与后邻重叠 | `STFS_ERR_ALREADY_EXISTS` (-41) | `stfs.h` |
| 移除不存在的分区 | `STFS_ERR_NOT_FOUND` (-40) | `stfs.h` |
| 集合已满 / 盘放不下主备表 | `STFS_ERR_NO_SPACE` (-70) | `stfs.h` |

> `AC-D0.9` 要求"表头 CRC / 条目数组 CRC / 签名错 / 长度不足"**四类可区分**——
> 上表用 4 个互不相同的已有码满足（`-6` / `-120` / `-4` / `-24`），**不新增错误码**。

---

## 6. AC 覆盖索引（本批 31 / 31 条；`.25` 的机器判据在真机取证层）

| AC | 状态 | 点名用例 / 判据 |
| :--- | :--- | :--- |
| `AC-D0.1` | [x] | `d0_case_roundtrip()` / `d0_case_roundtrip_neg()`（样本 66 组） |
| `AC-D0.2` | [x] | `d0_case_ondisk()` / `d0_case_ondisk_neg()`（含与 `stfs.h` 单一事实源对拍） |
| `AC-D0.3` | [x] | `d0_run_guid_independent()`（独立读取器，不调用 `d0_guid_*`） |
| `AC-D0.4` | [x] | `d0_run_guid_independent()` + `--mutate-guid-identity`（改恒等后必须报红） |
| `AC-D0.5` | [x] | `check_ac_d0_5()`（全仓扫描：命中文件数 == 1） |
| `AC-D0.6` | [x] | `mbr_case_roundtrip()` / `mbr_case_roundtrip_neg()` |
| `AC-D0.7` | [x] | `mbr_case_malformed()`（签名错 / 长度 511 / 32 位回绕） |
| `AC-D0.8` | [x] | `gpt_case_roundtrip()` / `gpt_case_roundtrip_neg()`（1 / 128 / 盘尾备份表） |
| `AC-D0.9` | [x] | `gpt_case_malformed()`（四类畸形 + 单字节变异） |
| `AC-D0.10` | [x] | `gpt_case_backup_mismatch()`（六字段 + 两方向损坏，共 8 例） |
| `AC-D0.11` | [x] | `mbr_case_primary_limit()`（4 成功 / 5 报错） |
| `AC-D0.12` | [x] | `d0_run_gpt_independent()`（自备逐位 CRC32C + 手写偏移解析） |
| `AC-D0.13` | [x] | `gpt_case_priority()`（保护性 MBR 不上报为用户分区） |
| `AC-D0.14` | [x] | `align_case_combos()` / `align_case_combos_neg()`（9 组合 + 9 组"差 1 扇区"） |
| `AC-D0.15` | [x] | `align_case_end()`（恰好上限成功 / 超 1 扇区报错） |
| `AC-D0.16` | [x] | `d0_run_types()` + `check_ac_d0_16()`（源码字面量命中数 0） |
| `AC-D0.17` | [x] | `bs_case_init()`（块大小 0 / 非 2 的幂报错） |
| `AC-D0.18` | [x] | `bs_case_coexist()`（512 与 2048 交错）+ `--mutate-blocksize-static` |
| `AC-D0.19` | [x] | `check_ac_d0_19()`（"按 512 硬推"命中数 0） |
| `AC-D0.20` | [x] | `vol_case_create()`（重叠报错 / 相邻成功 / 多 1 扇区报错） |
| `AC-D0.21` | [x] | `vol_case_remove()`（中间移除后两侧完整 + 空洞报告） |
| `AC-D0.22` | [x] | `vol_case_resize()`（缩小于已用报错 / 扩重叠报错 / 扩恰好上限成功） |
| `AC-D0.23` | [x] | `check_ac_d0_23()`（不 include `meta_internal.h` / `journal.h` / `stfs_meta_layout.h` / `stfs_journal_layout.h`；`meta.h` 自 `AC-D0.24` 起为**允许的公开头**，见 `build.py` `FORBIDDEN_INCLUDES` 的说明） |
| `AC-D0.24` | [x] | `d0_run_format()`（`d0_format_layout()` 逐项对拍包 20 的布局常量与唯一实现点；卷缓冲区在固定 LBA 上读回自洽的 104 B 总账与 120 B 引导表（`d0_format_request_t` 136→152）），负对照 `check_ac_d0_24_neg()`（把布局公式内联进 `D0` 的**临时副本** ⇒ F 段必须红，正式源零污染） |
| `AC-D0.25` | [x] | **载体在真机取证层**（真固件 QEMU+OVMF，非本包 `test/`）：**`D0` 的接口建分区 + 格式化** → `20` 按偏移打开 → `30`/`40` 读同一份卷级事实；`same_512_vs_4096=1`、`fw child same=1`，负对照（`+1`/`+512`/`+2048` 与错位置）全红。证据：`verify/vm_smoke.py` **268 项 / 0 失败**（本批由 234 项增至 268 项） + 宿主 `tools/d0_mkfs`（整盘/单分区两模式）。详见 `FREEZE.md` §6.4 / §6.5 |
| `AC-D0.26` | [x] | `check_ac_d0_26()`（设备路径 / 宿主工具 / IO 调用扫描） |
| `AC-D0.27` | [x] | `check_ac_d0_27()`（`FREEZE.md` 两条固定字符串） |
| `AC-D0.28` | [x] | `test/test_static.c` 编译期尺寸断言 + `check_ac_d0_28_neg()`（注入 93 必编译失败） |
| `AC-D0.29` | [x] | `test/test_static.c` 的 `_Alignof == 8` + `check_ac_d0_29_neg()`（`uint32` 结构体必失败） |
| `AC-D0.30` | [x] | `check_ac_d0_30()`（`malloc`/宿主头命中数 0） |
| `AC-D0.31` | [x] | `check_ac_d0_31()`（30 条各 1 正例 + 1 负对照；删掉一条负对照必须报红） |
| `AC-D0.32` | [x] | **E4-补**：`STFS_FORMAT_ZERO_METADATA` 有实现 —— `test/test_vformat.c` 埋脏后格式化，断言"总账区尾部第 400 扇区 / 事件区 / 事件借用区必须为 0"且"新结构仍合法"；负对照=不传标志位时同处**仍是 0xAA** + 未定义位 ⇒ `INVALID_ARG` 且零设备写 |
| `AC-D0.33` | [x] | **E4-补**：`STFS_FORMAT_VERIFY` 有实现 —— 回读校验走包 40 的 `stfs_meta_ledger_verify(STFS_CHECK_LEDGER)` + `stfs_meta_boot_probe()`；负对照=设备**写成功但不落盘**时 `flags=0` 仍 OK、`flags=VERIFY` 必须 `-120` |
| `AC-D0.34` | [x] | **E4-补 / task-200 改判据 / task-228 清理**：卷头在 **API 路径**落盘 —— 首扇区埋 `NTFS    ` 残留后格式化，断言残留消失 + 偏移 0 = `STFSHEAD` + 末两字节 `'F','S'`（**无 55 AA**）+ 偏移 0 非 x86 跳转 + LBA0/LBA2 两份 v3 卷头经包 20 `stfs_volhead_verify()` 各自全对（版本=3）；判据 B = 埋脏镜像与全 0 镜像的结构区（首 3 扇区）**逐字节相同**；负对照=格式化前必红 + 副本卷头改 1 位必红。（v2 的 `d0_selfdesc_*` 构造/校验器 task-228 已删） |
| `AC-D0.35` | [x] | **E4-补**：卷 uuid 带**设备身份** —— 两台不同设备 + 同 label + 同容量 ⇒ uuid 必须不同（旧实现会撞）；同设备同入参可复现；版本位/变体位固定 0（不伪装 RFC 4122 v4）；负对照=不给设备路径 ⇒ `NOT_SUPPORTED` 且零设备写 |

> `AC-D0.32`~`.35` 的编号在框架窗口 `[1,31]` 之外（`ac_last` 不动，同 `AC-D0.25` 的处置口径），
> 齐备性由本包的 `AC-D0.31` 注册表自检覆盖。

---

## 7. 复现命令

```bash
python D0-卷与分区管理/build.py                  # 构建 + 全部用例 + D0 专属判据（推荐）
python D0-卷与分区管理/build.py --clean
python D0-卷与分区管理/build.py --mutate-guid-identity      # 只跑"转换改恒等"的变异（证明 AC-D0.4 有牙）
python D0-卷与分区管理/build.py --mutate-blocksize-static   # 只跑"块大小落静态变量"的变异（证明 AC-D0.18 有牙）
python tools/build_d0_mkfs.py                     # 构建格式化入口工具（AC-D0.24 的工具面）
python verify/check_deps.py --link-smoke          # 跨包权属 + 合并链接冒烟
python verify/header_coexist.py                   # 公开头共存矩阵 + API 符号遮蔽
python verify/quality_scan.py                     # 纸面完成 / 冻结记录形式 / BOM
```

---

## 8. 与开发包的冲突登记（**按实测，不圆**）

| # | 开发包原文 | 实测 | 本包的做法与依据 |
| :-: | :--- | :--- | :--- |
| 1 | §2.1「需要布局常量时（如扇区字节数 `STFS_ST_SECTOR_BYTES`）从 `20-兼容层与安全路径/stfs_disk_layout.h` 取」 | 该常量**不在**包 20，而在 `30-存储抽象层/stfs_storage_layout.h:58`（30 的注释亦写明"不用 20 包内部宏，那是未导出的实现细节"） | 按实测 `includes` 包 30 的公开头；不复制常量（`§2.2` 禁止）、不写字面量 `512`（`AC-D0.19` 禁止）。统筹已认定按实测执行并回写规范 |
| 2 | §2.3「S1 纯逻辑层阶段**无** `link_only` —— 不真跑别包源」 | `AC-D0.8` / `.9` / `.12` 的 GPT 生成/解析与独立复算**都需要 CRC32C**，而 §3 明令「算法归包 20 的 `safepath_crc32c`，`D0` 不自写」 | 二者不可同时成立 ⇒ 本批 `link_only` 引 `20-.../safepath_crc32c.c`（"纯逻辑"指**不碰设备 IO**，不等于不引别包纯函数）。统筹已认定按 §3 优先 |
| 3 | §8.3「若拾取机制要求包目录名匹配 `<包号>-<包名>`，则实现批次用 `D0-卷与分区管理/`」 | 门禁的实际包发现正则是 `^(?:\d{2}\|[A-C]0)-`（`verify/stfs_pkg.py:226`、`run_all.py:27`、`gate_all.py:51`、`quality_scan.py:48`），**`D0-` 不被匹配** ⇒ 包不会被拾取 | 按最小改动把 4 处 `[A-C]0` 扩为 `[A-D]0`（各 1 字符，与 `COORDINATION.md` §7 #55 修 `B0` 同类同法）；`stoa-impl/README.md` 的说明同步。**共享设施改动已在交付说明单独列出并过权责审计** |
| 4 | `AC-D0.7` 负对照原文「条目内起始 LBA + 扇区数溢出 `uint64`」 | MBR 的 LBA 字段是 **32 位**（`uint32`），`uint64` 溢出**不可能发生** | 按可实现的最接近等价物落地：**末 LBA 必须能在 32 位 LBA 域内表达**（`start + count - 1 > 0xFFFFFFFF` ⇒ `STFS_ERR_INVALID_ARG`），夹具用 `start=0xFFFFFFF0, count=0x20`（真实回绕） |
| 5 | `AC-D0.8` 原文「主表与备份表内容必须互为镜像（条目数组与表头字段一致，仅 `MyLBA`/`AlternateLBA` 互换）」 | 真实 GPT 里备份表头的 `PartitionEntryLBA` **合法地不同**（指向盘尾的备份条目数组），且两个 `HeaderCRC32` 也因此不同 | 按 UEFI 规范落地：`MyLBA`/`AlternateLBA` 互换、`PartitionEntryLBA` **各自与自身位置自洽**（主表数组在主表头之后、备份数组紧邻备份表头之前）、其余字段与条目数组逐字节一致；`AC-D0.10` 的"`HeaderCRC32` 不一致"用例改为"改动该侧 CRC 字段 ⇒ 该侧自校验失败即报错" |
| 6 | §4.10 要求用 `_Static_assert` 锁定尺寸 | 六阶段构建的"无断言"扫描（`stfs_pkg.py` 阶段 5）**大小写敏感**查 `assert`，`_Static_assert` 会被判红（本仓硬纪律 4） | 统一用 `stfs.h` 的 `STFS_STATIC_ASSERT`（它正是展开为 `static_assert` / `_Static_assert` 的编译期断言），语义相同、机器判据兼容 |

---

## 9. 明确划界的事（防范围蔓延）

- `tools/d0_mkfs`（**本批新增**，`AC-D0.24` 的工具面）：`--whole-disk`（写分区表 + 建分区 +
  格式化）与 `--partition`（只格式化既有分区）两种模式；**直接调 `D0` 公开接口**
  （`d0_mbr_add_partition` / `d0_mbr_generate` / `d0_mbr_parse` / `d0_disk_classify` /
  `d0_format_layout` / `d0_format_volume`），类型字节只取 `stfs.h` 的 `STFS_MBR_TYPE_BYTE`；
  构建：`python tools/build_d0_mkfs.py`；
- `AC-D0.25` 的**机器判据在真机取证层**（`verify/vm_smoke.py`，真固件 QEMU+OVMF）：
  "经 `D0` 格式化入口产出的卷 → `20` 按分区起始偏移打开 → `30`/`40` 读到同一份事实"。
  宿主侧（`tools/d0_mkfs` + `stfs_meta_ledger_load`）**只算中间成功**，不构成验收；
  `D0` 格式化入口的**摆位**由本包自证（`AC-D0.24`）；
- 真实挂载 / 实机引导验收——**留人工**（`FREEZE.md` §6.2）。

---

## 10. 尾巴流 `W3` 裁定：块大小**不落** `stfs.h`（**已裁定 + 触发条件**）

> 题面：meta `StFS开发包/D0-卷与分区管理/开发包.md` §7 **待裁定项 2**
> 「块大小是否需要在 `stfs.h` 里增设字段」。**裁定与三类依据写在 [`FREEZE.md`](FREEZE.md)
> 附录（`W3` 裁定）**；本包**交付面零代码改动**（`d0_*` 与 `test/` 一字未改）。

一句话结论：**不落**——块大小继续走"**设备自述**（运行时唯一事实来源）+ **分区/卷描述记录**"
两条既有权责路；`stfs.h` 的字段**不是** `10-公共约定` §16.1 契约的必需项，而落字段要动 ABI
（API 仓 MINOR + 子模块指针与实现仓一并收口 + 各包配套 + **真机重取**），且把**设备级**事实
写进**卷级**结构在语义上不稳。

**裸盘无分区表时的实事**：块设备**总是**能报块大小（`10-公共约定.md:549` 实测
`vvfat=2048` / 裸盘 `512`），换算的唯一所有者是包 `20` 的 `sectors_per_block` 分支 ⇒
"不落"**不产生无解情形**。**触发条件**（何时推回并落地）见 `FREEZE.md` 附录：① 必须
在**无设备、无分区表**下读出块大小；② 原生面（`A0`）要求无分区表裸盘上正确显示块大小而
设备自述不可得；③ 要求卷内自述"制作时的块大小"。

---

## 11. E4-补（2026-11-11）：格式化面的三处"声明了但没实现"

> 触发：交付审计（`handoff-2026-11-11/blocks/lib-80-90-d0.md` §②.3）抓出三条，
> 全部按"必须修"处理（`原始设计语言九`：API 不能指空实现）。

### 11.1 两个格式化标志位此前**零实现**

- 事实：`stfs.h:969-970` 声明 `STFS_FORMAT_ZERO_METADATA` / `STFS_FORMAT_VERIFY`；
  改前 `d0_format.c` 里 `flags` 一词出现 **0 次** ⇒ 两位是"指空实现"。
- 现在：见 `AC-D0.32` / `.33`（README §6）。`ZERO_METADATA` **先清后写**（顺序即语义），
  `VERIFY` 走包 40 的两个**回读面**（`stfs_meta_ledger_verify` + `stfs_meta_boot_probe`），
  未定义位 `INVALID_ARG` 且**一次设备写都不发**。

### 11.2 快速格式化的「清残留 + 自述」此前只在工具面成立

- 事实：人类 2026-10-01 判据（`verify/T18-缺口上报.md:76-90`）要求"所有软件都不读错分区
  + 自己不被脏盘影响"；改前只有 `tools/d0_mkfs.c:1236/1238/1312` 写自述，
  **API 面 `d0_volume_format()` 全文件无 `d0_selfdesc_` 字样** ⇒ 经 API（= 经驱动）格式化的卷
  首扇区仍是脏的、没有自述 ⇒ 仍会被 DiskGenius 报成 `NTFS(隐藏)`。
- 现在（★task-200 改 / task-228 清理）：卷首是 **v3 卷头**（512 B，无跳转/无 55AA/无 BPB），
  由 `d0_format_volume()` 委托包 40 的 `stfs_meta_ledger_format()` 随卷结构一起落盘（唯一写点）；
  D0 本层不再写 v2 自述（`d0_vf_write_selfdesc` 已撤，v2 构造/校验器 `d0_selfdesc_build_vbr/build_super/verify`
  已删），`VERIFY` 时由 `d0_vf_check_selfdesc()` 回读 **LBA0/LBA2 两份卷头**交包 20 `stfs_volhead_verify()` 判。
  见 `AC-D0.34`。

### 11.3 卷 uuid 是"只按 label+容量"的确定性派生，且伪装 v4

- 事实：改前 `d0_format.c` 的 `d0_vf_uuid()` 只混 `(label, volume_sectors)`，并把版本位置 4、
  变体位置 10xxxxxx ⇒ ① 两台不同设备 + 同 label + 同容量**撞同一个 uuid**（uuid 是跨挂载
  稳定卷 id 的来源）；② 外部工具会按"122 位随机"理解它，实际熵只有两个已知输入。
- 现在：派生混入 `opts->device`（`stfs.h:978` 的接口路径，本层唯一能拿到的设备身份），
  版本位/变体位**固定 0**；**不给设备路径 ⇒ `STFS_ERR_NOT_SUPPORTED`**（不回落成旧派生）。
  见 `AC-D0.35`。
- **仍未具备（如实登记）**：`stfs.h` 目前**没有**"调用方提供 uuid"的通道；
  `stfs_sp_device_t`（`20/safepath.h:151-165`）里也**没有**序列号一类稳定设备标识
  （只有 `cookie` 与函数指针，`cookie` 是宿主私有、无契约）⇒ 真正的"按序列号派生"
  要等 API 补 uuid 入参通道（已在 `handoff` 报告 §③ R4 报给 Lead）。

### 11.4 复跑

```powershell
python D0-卷与分区管理/build.py
# 期望尾部：
#   [D0-AC-D0.32] PASS / [D0-AC-D0.32-NEG] PASS
#   [D0-AC-D0.33] PASS / [D0-AC-D0.33-NEG] PASS
#   [D0-AC-D0.34] PASS / [D0-AC-D0.34-NEG] PASS
#   [D0-AC-D0.35] PASS / [D0-AC-D0.35-NEG] PASS
#   全部通过（六阶段构建 + D0 专属判据 + 负对照）
```

---

## 裁定 7 的落地读法（2026-11-12，人类裁定）

> 原文（九、工程治理，夹在「API 不能指空实现」与「GATE 机制」之间）：
> 「不做检测：落设计规范铁则。」

**唯一读法**：**不要靠"事后检测"来保证正确性；把要求写成规范铁则，让不合规的东西根本进不来。**

⚠️ 它**不等于**"不要写测试/不要判据"——同节「预开发：上库即正式，即使测试版也要求全绿」恰恰要求判据齐全。分工：

| 概念 | 是什么 | 落在哪 |
| :--- | :--- | :--- |
| **判据 = 门禁** | 不合格的东西**进不来**（构建/提交期就红） | `build.py` 判据段、编译期断言、`AC-*` 负对照 |
| **检测 = 巡检** | 已经进来了，事后扫一遍 | 事后扫描脚本、台账棘轮、人工复核 |

写新判据前先问：**"能不能让它在结构上就不可能写错？"** 能 → 用结构（编译期断言 / 类型 / 唯一实现点）；
不能 → 退回判据；**最差**是"先放进来、再靠巡检兜底"。

### 本包自查：现存"先放进来、再靠检测兜底"的地方（**列出，不擅自改**）

| # | 地方 | 为什么算"先放进来、再靠检测兜底" | 结构化的修法（**未做，待裁**） |
| :-: | :--- | :--- | :--- |
| D-1 | `SPEC.ac_markers_required=False` | 框架层对"本包没有逐条 AC 证据"只打 NOTE、**不判红** | 本包已用 `check_ac_d0_31` 补上"源码侧 + 运行期侧"两处判据；但框架窗口 `[1,31]` 里 `AC-D0.25` 本就无包内标记（真机取证层）⇒ 要开 `ac_markers_required` 须先让框架支持"区间内豁免"。**归 Lead/验证线** |
| D-2 | `d0_volume_create` / `_remove` / `_resize` | 有实现、有用例，**但生产消费者只有测试**（`tools/d0_mkfs` 仍自己拼 MBR） | 让 `d0_mkfs --whole-disk` 的建分区路径**经** `d0_volume_create` 判定。**归工具线/Lead**（`tools/` 不在本包 scope） |
| D-3 | 测试的静态夹具（`g_vol` 等大缓冲） | 夹具自己维护大块静态内存，越界只能靠断言发现（不是结构保证） | 夹具收敛成"容量 + 每次访问前界检查"的单一入口（`test_vformat.c` 的**写路径**已做界检查，**读路径**仍是直接索引） |

> 自查口径：只列事实（哪一处 / 为什么算"先放进来" / 结构化修法），**改不改由 Lead/人类定**——
> 尤其涉及改已导出签名（铁则 3）或动 `verify/**`（不在本包 scope）的那些。

## 消费面声明（2026-12-14）

- d0_gpt_verify_mirror：**a 类（该接没接）**——实现与用例在（d0_part_table.c:624），
  但 d0_mkfs 写完 GPT 主/备表后**没有调它**。产品路径消费者仍为 0。
  接它要改 tools/d0_mkfs.c 的 GPT 写路径，而该路径正在另一个 worktree 修（U-11 --table gpt），
  此时改同一段会撞车 ⇒ 本轮不动，交回 lead 排。
- 其余导出（d0_volume_format）已被 tools 与 05 消费，不在本声明内。

台账：verify/api-consumer-baseline.txt；闸门：python verify/api_consumers.py。