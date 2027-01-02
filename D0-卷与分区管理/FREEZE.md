# 冻结记录 · D0 卷与分区管理

> 本文件是**本包的冻结公告**：记录冻结基准、验证证据、已知边界与冻结后变更策略。
> 规范层看 meta 仓的 `StFS开发包/D0-卷与分区管理/开发包.md`；代码层说明看同目录 `README.md`。
>
> 用法与骨架来源：`stoa-impl/verify/template/FREEZE.md`。**`§0 冻结次序` 是必需首节。**

---

## 0. 冻结次序（先看这段）

> 这一节是**标记形式**，所有实现包的 FREEZE.md 都必须有，且**只追加、不覆盖**。

| 项 | 值 |
| :--- | :--- |
| 本次冻结 | **第 1 次冻结**（一期 · 环节2 期间；范围＝`S1` 最小切片：**分区表读写纯逻辑层**） |
| 基线提交（新增本记录的那次） | **新增本记录的那次提交**（不写死哈希，命令式自述） |
| 其上的跟进提交 | 暂无（首次冻结） |
| 当前指针 | **以父仓 gitlink 为准**：meta 仓下 `git ls-tree HEAD stoa-impl`；本记录提交后指针即指向本记录所在提交 |
| 规范锚点 | meta 仓 `StFS开发包/D0-卷与分区管理/开发包.md`（首次冻结）＋ `10-公共约定.md` §15 / §16 / §16.5 |
| 上游依赖（只读消费） | 包 `20` 的 `safepath.h`（CRC32C，`link_only`）；包 `30` 的 `stfs_storage_layout.h`（`STFS_ST_SECTOR_BYTES`） |
| CI 证据 | 本记录先登记**本地门禁**结果；CI run 号由统筹在合并 `main` 后登记 |

**两条形式要求**（踩过坑，务必遵守）：

1. **不写死"当前指针"的哈希**——冻结记录写下的那次指针在本记录提交瞬间就过期，
   统一写成上面的命令式自述（以父仓 gitlink 为准）。
2. **多次冻结只追加**——后续冻结新增一节，不改写本节；"首次 = 本记录所在提交"这个对比基准永远可用。

---

## 1. 冻结基准

| 项 | 值 |
| :--- | :--- |
| 冻结范围 | `D0-卷与分区管理/` 下的**全部交付面**：`d0_guid.{h,c}` / `d0_part_table.{h,c}` / `d0_volume.{h,c}` / `d0_geometry.{h,c}` / `d0_format.{h,c}` / `test/`（11 个用例文件）/ `build.py` / `README.md` / 本文件 |
| 冻结基准 | **第 1 次冻结**：新增本记录的那次提交（其上跟进见 §0 与 §6.5） |
| 规范锚点 | `StFS开发包/D0-卷与分区管理/开发包.md`（§1.4 纯逻辑层边界 / §4 验收清单 / §8 开工清单） |
| 磁盘格式 | **本包不定义任何盘上格式常量**（布局归 `20`/`30`/`40`/`50`）；只引用 UEFI 规范的公共尺寸（GPT 表头 92 / 条目 128 / 数组最小 16 KiB / MBR 条目 16 / MBR 扇区 512 / GUID 16），并**编译期**锁定 |
| 依赖面（只读消费） | 包 `20` `safepath.h` 的 `stfs_sp_crc32c()`（**CRC32C 不自写**，`§3`）与 `stfs_sp_placement_t`（卷定位）；包 `20` `stfs_disk_layout.h` 的布局常量与 `stfs_layout_*()`（**推导的唯一实现点**）；包 `30` `stfs_storage_layout.h` 的 `STFS_ST_SECTOR_BYTES`（FS 扇区字节数的唯一事实源）；包 `40` `meta.h` 的 `stfs_meta_ledger_format()`（**卷结构产出的唯一所有者入口**，`AC-D0.24` 起） |
| 验收标准 | 开发包 §4 的 `AC-D0.1` … `AC-D0.31`，本批落地 **31 条**（`AC-D0.25` 的机器判据在真机取证层，见 §6.4 / §6.5） |

### 1.1 本批落地的 AC 与点名用例

| AC | 状态 | 点名用例 / 判据 | 证据命令 |
| :--- | :--- | :--- | :--- |
| `AC-D0.1` | [x] | `d0_case_roundtrip()` / `d0_case_roundtrip_neg()` | `python build.py` |
| `AC-D0.2` | [x] | `d0_case_ondisk()` / `d0_case_ondisk_neg()` | 同上 |
| `AC-D0.3` | [x] | `d0_run_guid_independent()`（独立读取器） | 同上 |
| `AC-D0.4` | [x] | `d0_run_guid_independent()`（变异用例）+ `build_variant()` 定向变异 | 同上 |
| `AC-D0.5` | [x] | `check_ac_d0_5()`（全仓源码扫描）+ `d0_case_ondisk()` | 同上 |
| `AC-D0.6` | [x] | `mbr_case_roundtrip()` / `mbr_case_roundtrip_neg()` | 同上 |
| `AC-D0.7` | [x] | `mbr_case_malformed()` | 同上 |
| `AC-D0.8` | [x] | `gpt_case_roundtrip()` / `gpt_case_roundtrip_neg()` | 同上 |
| `AC-D0.9` | [x] | `gpt_case_malformed()` | 同上 |
| `AC-D0.10` | [x] | `gpt_case_backup_mismatch()` | 同上 |
| `AC-D0.11` | [x] | `mbr_case_primary_limit()` | 同上 |
| `AC-D0.12` | [x] | `d0_run_gpt_independent()`（独立解析器 + 自备 CRC） | 同上 |
| `AC-D0.13` | [x] | `gpt_case_priority()` | 同上 |
| `AC-D0.14` | [x] | `align_case_combos()` / `align_case_combos_neg()` | 同上 |
| `AC-D0.15` | [x] | `align_case_end()` | 同上 |
| `AC-D0.16` | [x] | `d0_run_types()` + `check_ac_d0_16()` | 同上 |
| `AC-D0.17` | [x] | `bs_case_init()` | 同上 |
| `AC-D0.18` | [x] | `bs_case_coexist()` + `check_ac_d0_18_scan()` + 定向变异 | 同上 |
| `AC-D0.19` | [x] | `check_ac_d0_19()`（源码扫描）+ `bs_case_coexist()` | 同上 |
| `AC-D0.20` | [x] | `vol_case_create()` | 同上 |
| `AC-D0.21` | [x] | `vol_case_remove()` | 同上 |
| `AC-D0.22` | [x] | `vol_case_resize()` | 同上 |
| `AC-D0.23` | [x] | `check_ac_d0_23()`（源码扫描）+ `vol_case_resize()` | 同上 |
| `AC-D0.24` | [x] | `d0_run_format()`（`test/test_format.c`）+ `check_ac_d0_24_neg()`（临时副本内联公式 ⇒ F 段必红） | `python build.py` |
| `AC-D0.25` | [x] | `verify/vm_smoke.py`（真机取证层）+ `tools/d0_mkfs`（宿主格式化入口）：**本包 `test/` 不含该判据** | `python verify/vm_smoke.py` |
| `AC-D0.26` | [x] | `check_ac_d0_26()`（设备路径/工具/IO 白名单扫描） | 同上 |
| `AC-D0.27` | [x] | `check_ac_d0_27()`（本文件固定字符串检查） | 同上 |
| `AC-D0.28` | [x] | `test/test_static.c` 的编译期尺寸断言 + `check_ac_d0_28_neg()` | 同上 |
| `AC-D0.29` | [x] | `test/test_static.c` 的 `_Alignof == 8` 断言 + `check_ac_d0_29_neg()` | 同上 |
| `AC-D0.30` | [x] | `check_ac_d0_30()`（分配器/宿主头扫描） | 同上 |
| `AC-D0.31` | [x] | `check_ac_d0_31()`（用例注册表逐条正例 + 负对照，30 条） | 同上 |

> **本批落地 31 / 31 条**（`AC-D0.24` 于 §6.5 闭环；`AC-D0.25` 的机器判据在真机取证层）。
> 第 1 次冻结时的"`AC-D0.24` / `AC-D0.25` 未落地"登记见 §6.1（**原文保留**，那是当时的事实）。

---

## 2. 验证证据

| 验证项 | 环境 | 结果 |
| :--- | :--- | :--- |
| 六阶段构建 + 全部用例（11 个用例文件、159 项检查） | Windows 10 x64 + `zig cc` 0.15（`verify/stfs_pkg.py` 六阶段） | ✅ 通过（0 失败） |
| `D0` 专属机械判据（源码扫描 + 文档 + 编译期负对照 + 两条定向变异 + `AC-D0.24` 的 F 段负对照） | 同上 | ✅ 全部 `PASS`，含 **30 条 AC 的正例与负对照**（`acs=30 negs=30`） |
| 跨包权属与去重（A~F） | `python verify/check_deps.py` | ✅ PASS |
| 合并链接冒烟（D 段，含负对照） | `python verify/check_deps.py --link-smoke` | ✅ PASS |
| 公开头共存矩阵 + API 符号遮蔽 | `python verify/header_coexist.py` | ✅ PASS |
| 机械质量扫描（纸面完成 / 冻结记录形式 / BOM） | `python verify/quality_scan.py` | ✅ PASS |
| 批次交付物存在性 | `python verify/check_batch_files.py --pkg D0-卷与分区管理 …` | ✅ PASS |
| **全仓门禁**（`gate_all.py`） | 由统筹在批次收口时**串行**执行 | ⏳ 统筹执行（本流按任务单不并发跑门禁） |
| CI 全量验收 | `main` 推送触发 | ⏳ 由统筹合并后登记 |

## 3. 复现命令

```bash
python D0-卷与分区管理/build.py                 # 构建 + 全部用例 + D0 专属判据
python D0-卷与分区管理/build.py --clean
python D0-卷与分区管理/build.py --mutate-guid-identity       # 证明 AC-D0.4 有牙
python D0-卷与分区管理/build.py --mutate-blocksize-static    # 证明 AC-D0.18 有牙
python verify/check_deps.py --link-smoke
python verify/header_coexist.py
python verify/quality_scan.py
```

## 4. 已知边界

**本包能做什么**（本批范围）：

- MBR 分区表的**解析与生成**（512 B 扇区，逐字节可往返；4 主分区上限；签名/长度/32 位回绕明确报错）；
- GPT 分区表的**解析与生成**（主表 + 备份表 + 表头 CRC32C + 条目数组 CRC32C；主备不一致一律报错）；
- **显示序 ↔ 盘上序（GPT 混合端序）转换的唯一实现点**（`d0_guid.c`）；
- 创建 / 移除 / 空间调整的**边界判定**（半开区间；重叠/越界/对齐/上限）；
- 对齐判定与**设备块大小的记录与报告**（**不做**块大小 ↔ 扇区换算）。

**本包不做什么**（越界会怎样）：

| 不做 | 越界调用的表现 |
| :--- | :--- |
| 不打开设备、不做任何 IO | 本包**没有任何** IO 调用（`build.py` 有 `CreateFile`/`fopen` 之类调用扫描） |
| 不做"设备块 ↔ 512 B 扇区"换算 | 换算归包 `20`（`§16.1`）；本包只把 `block_size` 原样记录并报告 |
| 不定义盘上布局常量 | 布局公式归 `20`/`30`/`40`/`50`；本包只调 `d0_geometry_gpt_layout()` 一处推导 |
| 不内嵌分区类型标识 | `0x7F` / 本 FS 的 GUID 字面量在非测试源里命中数必须为 0（`AC-D0.16`） |
| 不自行读文件系统元数据 | "已用空间"必须由调用方传入（`AC-D0.23`） |
| 不对不合法输入"猜"或"取整" | 签名/CRC/对齐/越界一律返回明确错误码，**不自动向上取整** |

## 5. 冻结后变更策略

| 变更类型 | 要求 |
| :--- | :--- |
| 缺陷修复 / 行为改动 | 重跑 §2 全套 + 在本文件**追加**记录 + 更新 CI 证据 |
| 盘上结构变更 | UEFI 规范尺寸由**编译期断言**锁定；确需变更时同步改断言、README 与用例，并说明与规范的对齐依据 |
| 新增验收标准 | 沿用 `AC-D0.<序>` 前缀，在 meta 仓 `开发包.md` 追加条目并标记 `[x]`（附测试函数名），**不删除原条目** |
| 跨包接口变更 | 先改 meta 仓规范并裁定；**不得**单方面改对方的冻结头（`20`/`30` 的头只读） |
| 新增错误码 | **本包不得新增**（走 API 仓 MINOR 流程，开发包 §2.1 / §8.4）；一律复用 `stfs.h` 已有负值域 |

---

## 6. 未具备项与留人工项（**不许静默跳过**）

### 6.1 本批未落地的 AC（后续批次）

| AC | 未落地原因 | 依赖 |
| :--- | :--- | :--- |
| `AC-D0.24` 格式化入口调用既有布局常量 | 开发包 §8.1 明文把 `test/test_format.c` 划归**后续批次**；本批不做格式化入口（§8.4「不写 `tools/` 的 `--whole-disk`」） | 包 `20` 的布局接口 + `tools/` 消费面 |
| `AC-D0.25` 格式化产出的卷可被包 `20` 按偏移打开 | 同上；且开发包 §5.2 明示 `AC-D0.25` 在 **S2（包 20 的"按偏移打开 + 按实测块大小"加性扩展）未就绪前记为 BLOCKED**，不得记 PASS 也不得跳过 | 包 `20` 的加性扩展（S2） |

### 6.2 三条验收口径（照开发包 §6，必须写明）

1. **工具面先行不构成验收**——`S1` 的数字只用于自测与取证；
2. **真实挂载未验，留人工**——`A0`/`80` 的真实挂载必须由人在隔离环境（独立虚拟机或专用测试机）执行；
3. **实机引导未验，留人工**——`B0` 的实机引导同理。

### 6.3 实机安全红线（死线）声明

本包全部测试与构建**只在内存夹具与 `F:\Workspace\**` 下的构建产物里发生**：
不打开任何物理盘/真实卷（**只读打开也算**）、不调用任何宿主分区/格式化工具、
不安装任何驱动或服务、不让虚拟机指向物理磁盘。`AC-D0.26` 的扫描是这条红线的机器判据。

### 6.4 后续进展：`AC-D0.25` 的**核心命题**已在真固件成立（2026-09-26 · 统筹代改）

> **只追加**：§6.1 的原始登记（"未落地 + 依赖 S2"）**一字未改** —— 它记录的当时事实仍成立：
> `AC-D0.24` 至今**未落地**。本节记录**之后**发生的事实变化。

**判定**：`AC-D0.25` 的**字面**要求是"**格式化产出的**卷可被包 `20` 按偏移打开"。拆开看：

1. **"`D0` 建出的分区 → `20` 按偏移打开 → `30`/`40` 读到同一份卷级事实"** ⇒ **已具备**（真机取证）；
2. **"经 `D0` 的格式化入口产出"** ⇒ **仍未具备**（`AC-D0.24` 未落地）。

⇒ 故本包对 `AC-D0.25` 记 **"核心命题已具备（真机取证层）；字面闭合待 `AC-D0.24`"**，
**不整条判 PASS**（不许把一半说成全部）；`AC-D0.24` 的"未落地"状态**不变**。

| 项 | 值 |
| :--- | :--- |
| 验证载体 | **由 `verify/image_e2e.py`（L1 镜像级）改为真固件取证层**：`tools/vm/d0_mkpart.c`（宿主侧**用 `D0` 的公开接口**建带 StFS 分区的真镜像）+ `tools/vm/uefi_partition.c`（固件侧取证）+ `verify/vm_smoke.py`（断言层）。依据 `COORDINATION.md` §5.9 判据 1「真机为准，但只做最小修正：改**验证载体**并写明依据」；**真固件比 L1 镜像级更强**——它走的是固件真实的 `EFI_BLOCK_IO` |
| 实测（真固件 QEMU + OVMF） | `verify/vm_smoke.py` **234 项 / 0 失败**。关键行：`MKPART OK start_lba=2048 count_sectors=262144 type=127`（分区由 `D0` 的接口建出，类型字节取自 `stfs.h` 单一事实源）→ `PART 512 20 offset_attach rc=0`、`start_lba=2048`、`volume_sectors=262144` → `PART 512 30 open rc=0`、`cluster_count=23878` → `PART 512 40 ledger rc=0`、`valid=1`、`root_log_cluster=2`、`checkpoint_cluster=1` → **`same_512_vs_4096=1`**（同一份镜像挂成 512 与 4096 两种真设备，卷级事实**逐项相同**）→ **`fw child same=1`**（与固件**自己的**分区子句柄两条路同义） |
| 负对照（都真红） | 偏移 `+1`（设备块不对齐）、`+512`（设备块对齐但**簇不对齐**）、`+2048`（4Kn 专属）⇒ 都报 `STFS_ERR_INVALID_ARG(-20)` 且 **reads=0**（**绝不自动取整**、**零读**）；错位置（`+512` 放宽簇 / `+4096`）⇒ 读总账 `rc=101`（若实现偷偷向下取整回卷起点，这里会变成 `rc=0` ⇒ 判据有牙） |
| 前置（S2） | 包 `20` 的加性扩展已并入实现仓 `main`（其 `FREEZE.md` §0.1 有留痕）⇒ **BLOCKED 条件解除**（开发包 §5.2 已同步更新） |

**同批暴露的器具缺陷（本包无责，但值得记）**：取证器 `tools/vm/uefi_probe.c` 的
`stfs_vm_attach_offset()` 曾把 `inner` 建成**被调函数的栈局部**，而 `stfs_sp_offset_attach`
**持有**该指针（包 `20` `safepath.h` 明写"底层设备由调用方持有"）⇒ 真固件里
**`#UD 无效操作码`**（跳到 `0x00000000000B0000`，`serial.log` 停在 `PART 512 30 geometry rc=0`），
**宿主侧零复现**（根本没有那条路径）。修法：器具改为**自有静态池**持有该存储。
**教训**：凡是"持有调用方指针"的 API，器具的存储必须**比包装活得久**；`#UD` 跳到低位垃圾地址，
先怀疑**悬空函数指针**。（细节见包 `20` 的 `FREEZE.md` §0.1）

### 6.5 后续进展：`AC-D0.24` 落地 + `AC-D0.25` 字面闭环（2026-09-27）

> **只追加**：§6.1 的原始登记（"`AC-D0.24` 未落地 + `AC-D0.25` 依赖 S2"）**一字未改**；
> §6.4 亦**一字未改**。本节记录**之后**发生的事实变化。

**本节数字全部抄自本次提交内 `D0/build.py` 的实测打印**（`python D0-卷与分区管理/build.py`）：

```
[D0-AC-D0.24] PASS sec_lba=99328 backup=99840
[D0-AC-D0.24-FMT] PASS ledger=65536 backup_ledger=131072
[D0-AC-D0.24-READ] PASS crc=0xCE0B3ED2
[D0-AC-D0.24-NEG] PASS （卷起点错 1 扇区 / 内容改 1 位 / CRC 改 1 位）
    （格式化入口检查项 33；失败 0）
==== 检查项 159；失败项 0（本文件 0，其它用例文件 0）====
  [D0-AC-D0.24-NEG] PASS violations_clean=0 violations_inlined=1 命中：规则重写：`D0-卷与分区管理/d0_format.c`:126 …
  [D0-AC-D0.31] PASS acs=30 negs=30
```

**计数（前 → 后，两次实跑逐字对比）**：`acs 29 → 30`、`negs 29 → 30`（改动前那次跑出
`[D0-AC-D0.31] PASS acs=29 negs=29`）；新增用例文件的 `格式化入口检查项 0 → 33（失败 0）`；
既有 `==== 检查项 159；失败项 0 ====`（`test/test_static.c` 一档）**前后逐字相同**，即本批
**未删改任何既有检查项**。

**① `AC-D0.24`（格式化入口）—— 已落地**。边界划在两层之间：

| 层 | 归谁 | 落点 |
| :--- | :--- | :--- |
| "卷建在分区哪个 LBA、分几格给主/副总账与引导表" | **本包**（只**调用**包 20 的布局接口） | `d0_format_layout()`：常量取 `stfs_disk_layout.h`，推导取 `stfs_layout_secondary_ledger_lba()` / `stfs_layout_secondary_ledger_usable()` / `stfs_layout_boot_table_backup_lba()`；**本包内零推导重写**（F 段 `LAYOUT-SECONDARY-LBA` / `LAYOUT-BACKUP-BOOT-TABLE-LBA` 无未登记命中） |
| "盘上结构（v1 总账前缀 + 扩展记录 + 引导表主/副）怎么写" | **包 40**（唯一所有者） | `d0_format_volume()` **委托** `stfs_meta_ledger_format()`；本包不填充 `stfs_disk_ledger_t` 的任何字段、不 include 字段级内部头 |

- **正例**：`test/test_format.c` 的 `d0_run_format()`（由唯一 `main` 加一行调用，全包仍只有一个 `main`）。
  三组断言：① 摆位逐项对拍包 20 的常量与唯一实现点（含"分区过小 ⇒ `STFS_ERR_NO_SPACE`"与
  "非 1024 倍数容量的取整方向"独立复算）；② 卷缓冲区在固定 LBA 上读回自洽的 **88 B 总账**
  与 **120 B 引导表**（魔数 / `struct_size` / 版本 / 三件套自描述 / CRC32C / 主副逐字节镜像）；
  ③ 负对照（见下）。标记：`[D0-AC-D0.24] PASS`、`[D0-AC-D0.24-FMT] PASS`。
- **负对照（按规格 §4.8 原文：F 段必须 FAIL）**：`build.py::check_ac_d0_24_neg()` 用**临时副本**
  （把 `(cap/2) & ~((uint64_t)STFS_LAYOUT_SECONDARY_ALIGN_SECTORS - 1u)` 内联进 `d0_format.c` 的
  内存副本，**正式源码零污染**）交给 F 段的同一份判定实现（`verify/rule_registry.py`）：
  未篡改 ⇒ 0 条违规；内联 ⇒ **恰好 1 条**违规，命中行 `D0-卷与分区管理/d0_format.c:126`。
  标记：`[D0-AC-D0.24-NEG] PASS`。
- **另有三条"有牙"负对照**（在 C 用例内，纯逻辑）：卷起点**错 1 扇区** ⇒ 该处魔数与 CRC 都不成立
  （"分区起始偏移 ±1 扇区 ⇒ 解析失败"的最小模型）；总账**内容改 1 位** ⇒ CRC 判红；
  **CRC 字段改 1 位** ⇒ 同样判红。标记：`[D0-AC-D0.24-NEG] PASS`。
- **工具面**：`tools/d0_mkfs.c` + `tools/build_d0_mkfs.py`（宿主可执行入口，
  `--whole-disk` = 写分区表 + 建分区 + 格式化；`--partition` = 只格式化既有分区）。
  它**只调本包公开接口**（`d0_mbr_add_partition` / `d0_mbr_generate` / `d0_mbr_parse` /
  `d0_disk_classify` / `d0_format_layout` / `d0_format_volume`），类型字节只取
  `stfs.h` 的 `STFS_MBR_TYPE_BYTE`，卷偏移换算只走包 20 的 `stfs_sp_offset_attach()`。
  ⚠️ **按开发包 §5.4：工具面只算中间成功，不构成验收**。

**② `AC-D0.25`（格式化产出的卷可被包 20 按偏移打开）—— 两条半句都已具备**：

1. **"`D0` 建出的分区 → `20` 按偏移打开 → `30`/`40` 读到同一份卷级事实"** ⇒ 已具备（真机取证，
   基线为 §6.4 的 234 项 / 0 失败）；
2. **"经 `D0` 的格式化入口产出"** ⇒ 已具备（`d0_format_volume()` + `tools/d0_mkfs`：
   宿主实测 `40 ledger rc=0 valid=1 ext_valid=1 cluster=4096 secondary_lba=131072
   boot_table_lba=66048 boot_table_backup_lba=131584`，`result: D0_MKFS_OK`）；
3. **真机字面闭环**（镜像里的卷体**只**由 `D0` 的格式化入口产出，真固件里按偏移打开并打印
   `[D0-AC-D0.25] PASS` / `-NEG PASS`）⇒ **已落地（本次终验收）**：`tools/vm/d0_mkpart.c --vol-d0`
   把分区体**整段写零并回读复核**（`MKPART vol_zero_before_d0format=1`），随后 `d0_mkfs --partition`
   （即 `d0_format_layout()` + `d0_format_volume()`）在**该分区内就地产出**卷结构 ⇒ 镜像里
   "卷结构的唯一来源就是 `D0` 的格式化入口"。`verify/vm_smoke.py --timeout 240` 本次实测打印：

```
  === 2c. 卷体由 D0 格式化入口产出（d0_mkfs ← D0 公开面）===
  MKPART vol_source=d0-format(partition-left-empty) vol_bytes=134217728
  MKPART vol_zero_before_d0format=1 part_bytes=134217728
  image: …\part-d0.img sectors=264192 (129.0 MiB) cluster=4096 mode=partition
  layout: primary_ledger_lba=65536 primary_boot_table_lba=66048 secondary_ledger_lba=131072 boot_table_backup_lba=131584 usable=1
  format: D0 rc=0 40 rc=0 volume_sectors=262144
  verify: 40 ledger rc=0 valid=1 ext_valid=1 version=1 cluster=4096 boot_entries=0 root_log=2 checkpoint=1 secondary_lba=131072 boot_table_lba=66048 boot_table_backup_lba=131584
  result: D0_MKFS_OK
  [D0-AC-D0.25] PASS volume_from_d0_format=1 opened_by_partition_offset=1 ledger_facts_same_512_vs_4096=1
  [D0-AC-D0.25-NEG] PASS offset_plus1sector_rejected rc!=0 reads_after_bad_offset=0
  OK    [D0-AC-D0.25] PASS：产出的卷 → 按偏移打开 → 30/40 读到同一份事实
  OK    [D0-AC-D0.25-NEG] PASS：故意改错分区起始偏移 ⇒ 包 20 解析失败（PASS 不是恒真）
  OK    降级轮次里 [D0-AC-D0.25] PASS 仍在场（D0 产出的卷是独立镜像）
  OK    降级轮次里 [D0-AC-D0.25-NEG] PASS 仍在场
```

  真机串口里的关键行（产出的卷 → 按偏移打开 → 30/40 读到同一份事实）：
  块 `512` 与块 `4096` 两种真设备上均为
  `PART <bs> d0vol provenance=d0-format(empty_volume) part_start_lba=2048` /
  `offset_attach_open=1 volume_sectors=262144` / `ledger_read=1 valid=1` /
  `boot_table_lba=66048` / `boot_table_backup_lba=131584` / `secondary_lba=131072`，
  并 `PART same_512_vs_4096=1`。负对照（起始偏移 **±1 扇区**）为 `check/attach rc=20`、
  `reads after plus1sector=0`，且"偏移合法但位置错"时 `wrongpos facts rc=101`（**非 0**）。
  ⇒ 由此 `AC-D0.25` 的字面要求**两半句都已具备**；其**机器判据仍在真机取证层**，
  **不由本包 `test/` 自证**（`README.md` 状态表已注明载体）。

**③ 本批对既有判据的两处"按实测"调整（都是**放宽到公开面**，不是放水）**：

| 判据 | 原样 | 调整 | 依据 |
| :--- | :--- | :--- | :--- |
| `AC-D0.23` 禁区 include | 禁 `"meta.h"` / `"meta_internal.h"` / … | **移出** `"meta.h"`（包 40 的**公开头**），仍禁 `"meta_internal.h"` / `"stfs_meta_layout.h"`（字段级内部头）；负对照样本相应改为 `#include "meta_internal.h"` | 判据的本意是"已用空间的判定权在调用方"，它防的是**内部**头；`AC-D0.24` 的产出**必须**委托包 40 的公开入口 `stfs_meta_ledger_format()`。本包仍不碰任何盘上字段偏移 |
| `SPEC.link_only` | 仅 `safepath_crc32c.c` | 追加 20/30/40/50 的**实现源**（与 `tools/build.py` 的 `TOOL_PKGS` 同一份闭包） | `d0_format_volume()` 委托包 40 ⇒ 测试链接闭包必须带上 40 及其下游；这些源**不进**本包交付面、不参与本包的 UEFI 与无分配扫描（`link_only` 的语义）；`check_deps.py` A~F 全 PASS |

**④ 仍未做（逐条写清，不静默跳过）**：

- **`tools/README.md` 的工具清单**未同步 `d0_mkfs`（非本流交付物，避免范围蔓延）；
- **`AC-D0.24` 的 L1 镜像级端到端**（`verify/image_e2e.py` 扩展）：开发包 §8.1 明文把它划归
  后续批次，本批以"真机取证层"为载体（§6.4 的裁定）。

**⑤ 终验收实测（本次提交内逐条真跑，cwd = `stoa-impl-wtC`，均 `$PYTHONIOENCODING=utf-8`）**：

| # | 命令 | 实测结论 |
| :-: | :--- | :--- |
| 1 | `python D0-卷与分区管理/build.py` | 全过，exit 0；`acs=30 negs=30`；四个 `AC-D0.24` 系标记全打印（上文代码块即本次输出） |
| 2 | `python verify/check_deps.py` | `A~F` 全 PASS；`结论: PASS —— 口子已封` |
| 3 | `python verify/header_coexist.py` | 单包基线失败 0；两两共存失败 0 对；API 符号遮蔽 0 处（`stfs.h` 拥有 415 个名字） |
| 4 | `python verify/quality_scan.py` | `结论：PASS`（Q5 为既存提示 1 条，本批未新增） |
| 5 | `python verify/check_batch_files.py --pkg D0-卷与分区管理 --files … --root .` | 本批 7 个包内交付物全部落盘 OK |
| 6 | `python verify/vm_smoke.py --timeout 240` | **通过 268 项，失败 0 项**，exit 0；`[D0-AC-D0.25] PASS` 与 `[D0-AC-D0.25-NEG] PASS` 在**健康轮与降级轮都真的打印**（见 ②.3） |

> 六条门禁的实测输出与本节数字同源（同一次冻结状态下的实跑）；`build.py` 的改动前基线
> （`acs=29 negs=29`、`检查项 159`）由同一棵树上的 HEAD 版 `build.py` + HEAD 版 `test/test_guid.c`
> 实跑取得（**非手算**）。`AC-D0.25` 的判据机器落点在 `verify/vm_smoke.py`（真机取证层），
> 故 `D0/build.py` 的 `AC_REGISTRY` 仍为 **30 条**（不含 `.25`）。

---

## 附（`W3` 裁定）：块大小**不落** `stfs.h`（已裁定 + 触发条件 · 只追加）

> 题面：meta `StFS开发包/D0-卷与分区管理/开发包.md` §7 **待裁定项 2**
> 「块大小是否需要在 `stfs.h` 里增设字段」（现状：`stfs.h` 无任何块大小 / 分区字段）。
> 本流按 `尾巴流-起流.md` `W3` 给**裁定 + 三类依据 + 触发条件**。**本包交付面零代码改动。**

### 裁定

**不落**：`stfs.h` **不**增设块大小字段（`fs-api-design` 子模块指针不动，ABI 不变）。
块大小继续走**两条既有权责路**：① **设备自述**（运行时唯一事实来源）；
② **分区/卷描述记录**（`AC-D0.17` / `.18`，仅在存在分区表时）。

### 依据①：设计稿关于"块大小要记录"的原话 —— **没有原话（设计沉默）**

- 设计稿全文检索「块大小」：**0 处命中**；只有**簇大小**的规定 ——
  `新文件系统设计稿.txt:142`「簇大小：4KB（可配置为16KB/64KB）」，
  另有 `:226`「每层读一个头簇（4KB）」、`:508-509`「读/写扇区 带超时」。
- ⇒ "块大小要记录"的来源**不是设计稿**，而是 2026-09-26 **上级令**
  （「块大小这按实测来（分区时就有报告每块大小）」）与随后补入的 `10-公共约定.md` **§16.1**。
  **如实登记**：不拿设计稿当"要落字段"的证据（与"不许凭空定"的纪律一致）。

### 依据②：`§16` 契约现状（meta `10-公共约定.md:542-550`）

| `§16.1` 条款 | 对"落字段"的影响 |
| :--- | :--- |
| 块大小**一律按实测**：由**设备自述**给出，**分区时由分区管理面记录** | 契约已明确两条**来源**，**没有**要求它同时进入 `stfs.h` |
| FS 内部扇区单位恒 **512 B**（`STFS_ST_SECTOR_BYTES`，冻结格式不改） | 二者**不必相等** ⇒ 不是同一概念；API 里多一个"块大小"字段会让调用方误以为内部单位可变 |
| 换算的**唯一所有者** = 包 `20`（`sectors_per_block` 分支） | 权属已定；落字段**不增强**任何权责，只多一处要同步的自述 |
| 真机锚点：OVMF `vvfat` 报 **2048**、StFS 裸盘报 **512**，**同机共存** | ⇒ 块大小是**设备级**事实，同一卷在不同设备上可不同；写进**卷级结构**在语义上不稳 |

### 依据③：落与不落各自的代价

| 方案 | 代价 | 收益 |
| :--- | :--- | :--- |
| **落**（增字段） | 动 **ABI** ⇒ API 仓 **MINOR** 流程（`CHANGELOG` + `API-设计文档` + `index.d.ts` + 重打 tag）+ **子模块指针与实现仓一并收口** + 各包配套（20/30/40/50/70/B0/D0 逐个重走六阶段与 `verify_freeze`）+ **真机重取**（`vm_smoke` 全量重跑，一次只起一个 guest）；且把**设备**事实写进**卷**结构，属"用错层的自述" | 离线（无设备、无分区表）时能从卷级自述读到块大小 |
| **不落**（本裁定） | 依赖"设备自述 + 分区时记录"两条路。**风险写实**：**裸盘无分区表**时分区记录**不存在** ⇒ 只剩**设备自述**一条路（UEFI `BlockIo.Media.BlockSize` / 宿主平台对应报告）。真会缺的是**脱离设备**的场景（离线分析镜像文件要按原始块大小解释）——那是**工具面**诉求，不是卷格式诉求 | **零 ABI 成本**；不引入"卷级自述的设备事实"；不触发全仓重取 |

**裸盘场景的实事**：块设备**总是**能报块大小（`10-公共约定.md:549` 实测 `vvfat=2048` /
裸盘 `512`）⇒"不落"**不产生无解情形**；`20` 的 `sectors_per_block` 分支本就把
"设备自述 → 512 B 扇区换算"做完，`D0` 只在**有分区表**时把实测值记录下来。

### 触发条件（何时必须推回并落地）

出现下列**任一**真实需求、且无法由 `D0` 的分区记录或工具面镜像元数据满足时，重新裁定并走
API 仓 MINOR 流程：

1. 必须**在没有设备、也没有分区表**的条件下读出块大小（如离线取证工具要按原始块大小解释镜像）；
2. 原生面（`A0` / 系统磁盘管理）要求**无分区表裸盘**上正确显示块大小，而该值无法由设备自述取得；
3. 出现"同一镜像被搬到不同块大小设备上"的验收场景，且要求**卷内自述**一个"制作时的块大小"。

### 落地面

- **本包代码零改动**（`d0_*` 与 `test/` 一字未改，`build.py` 计数不变）⇒ 本节是**纯记录**，
  不触发 §终验收六条门禁的重跑。
- meta 侧两处文本（`10-公共约定.md` §16 追记「已裁定（不落）+ 触发条件」、
  `D0-卷与分区管理/开发包.md` §7 第 2 行改写）**待统筹回写**：本流按 `尾巴流-起流.md`
  §1「元数据仓只读参考、回写由统筹做」与 §4「不许改 `10-公共约定.md`」**未写 meta**，
  已在汇报 §7 卡点点名，并给出可直接落笔的文本。

---

## 附：批 B7 收口——格式化请求的地址域宽化（只追加，2026-10-24）

| 面 | 旧 → 新 | 位置 |
| :--- | :--- | :--- |
| 格式化请求 3 个簇号 | u32 → `stfs_cluster_t`（u64） | `d0_format.h` `d0_format_request_t::root_log_cluster` / `checkpoint_cluster` / `crossfile_start_cluster` |
| 请求结构尺寸 | **136 → 152 B** | 静态断言同步：`sizeof(d0_format_request_t) == 152u`（三个 u64 + `crossfile_clusters` 与 `journal_total_bytes` 之间 4 B 对齐空位） |

- **计数域不动**：`crossfile_clusters` 仍是 `uint32_t`（人类裁定口径「地址 u64 / 计数 u32」）。
- `d0_format_layout_t`（64 B）/ `d0_format_result_t`（88 B）**无簇号字段 ⇒ 尺寸不变**，断言未动。
- 旧调用方（按 136 传 `struct_size`）会因 `struct_size` 不足被 40 的格式入口如实拒绝
  （`ledger.c` 的 `req->struct_size < sizeof(...)` 判据），不会把新结构当旧结构解释。
- **"旧卷不再保证可读"**：请求结构是**调用方内存面**，不落盘；盘上影响来自它所填的三簇号
  （由包 40 宽化承担，见 `40-元数据引擎/FREEZE.md` §8.6）。

**链接闭包补登（非本包逻辑缺陷，如实登记）**：`df3e7b2` 在 40 的 `ledger.c` 里加了
`stfs_meta_alloc_walk_used()`（调用文件层），本包 `build.py` 的 `link_only` 未登记文件层 ⇒
测试链接期报未定义符号。本批把 40 的文件层及其依赖（file/dir/dirhead/handles/names/attrs/event）
补进链接闭包，与 `40/build.py` 的 `sources` 同口径；`AC-D0.31` 的 AC 标记自检随测试二进制
可链接而恢复全绿（此前 22 条标记"缺失"是**测试没编译出来**的连带症状）。

**实测**：`D0/build.py` 六阶段 + D0 专属判据 + 负对照**全部通过**（`AC-D0.4-MUT` / `AC-D0.18-NEG`
两条变异/负对照恢复为 PASS）。

---

## 附：2026-11-13 晚补 —— 调用方**工作内存不足**的错误码口径（**只追加**）

> 阅读口径：上文各节**逐字保留**；本节只登记一处错误码口径的更正，不改任何实测数字。

**改了什么**：`d0_volume_format()` 里 `ctx_size < need`（`need = sizeof(40 ctx) + cluster + cache`）
原来回 `STFS_ERR_NO_SPACE(-70)`，现改为 **`STFS_ERR_BUFFER_TOO_SMALL(-24)`**。

**为什么**（不是喜好，是既有约定）：
1. `stfs.h` 里"调用方给缓冲、容量不足"的既有口径就是 `BUFFER_TOO_SMALL`
   （原文：`out->mutated_subjects` 由调用方给缓冲，容量不足 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`（不截断））；
2. `NO_SPACE(-70)` 在本仓的用法是"**卷/分区放不下**"——本函数上面 `d0_format_layout()` 那条正是它；
   两件事混用会让调用方把"我的 scratch 太小"读成"这张盘太小"，**动作完全不同**（扩缓冲 vs 换盘）。
3. **不是缺档**：本仓已有 `-24` 这一档，不需要新错误码；只需把这一处用对。

**判据**：`tools/adversarial_probe.c` 的 **B08c-b**（`ctx_size = 64 B ≪ 所需`）——
它把前置（合法设备描述符 + 设备路径）全部满足，**这才真正走到**这条分支；
原 B08c 因为没给 `device`，被更早的"无从获得身份 ⇒ `NOT_SUPPORTED`"截胡（契约 `stfs.h` v1.8.0 尾部），
现在拆成 **B08c-a**（device 缺失 ⇒ `NOT_SUPPORTED`，按契约）与 **B08c-b**（ctx 太小 ⇒ `BUFFER_TOO_SMALL`）。

**实测**：D0 六阶段全过、检查项 **159 + 627 = 786**、失败 0（数字未变：只换了一个返回码）；
`verify/adversarial_e2e.py` 的 `adversarial_probe[misuse]` 由 **28/1 → 30/0**。

---

## 2026-12-16 变更（三档簇大小判据收编，行为零变化）

- `d0_format_marker.c:124` 的三档判据改为契约的 `STFS_CLUSTER_SIZE_VALID(c)`；
  `build.py` 的 `link_only` 增列 30 的 `stfs_geo.c`（30 新增 TU，只为闭包完整）。
- **取值与判据未变**（仍只收 4096 / 16384 / 65536）。
- 验收：本包六阶段 + 专属判据 + 负对照全绿（rc=0）。