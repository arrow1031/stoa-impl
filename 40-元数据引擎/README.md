# 40 · 元数据引擎 — 实现说明

> 本文件是**代码层**说明（怎么实现的、为什么这么实现）。
> 规范层看 meta 仓的 [`开发包.md`](https://github.com/arrow1031/stoa/blob/main/StFS开发包/40-元数据引擎/开发包.md)；
> 全局约束看 [`10-公共约定`](https://github.com/arrow1031/stoa/blob/main/StFS开发包/10-公共约定.md)；
> 对外 C ABI 看本仓子模块的 [`stfs.h`](../fs-api-design/stfs.h)。
>
> **状态**：`AC-40.1` ~ `AC-40.13` 全部通过（主测试二进制**1308 项检查 / 0 失败**，容量批次另 123 项；Windows 宿主；变异 **15/15**），
> 另有**变异测试**：注入 15 处定向缺陷，15/15 被对应 AC 抓到、0 漏（含 R1-v1 退役批次的
> 「头闸门」定向变异；计数原写 14，B9 复核时与 `mutate.py` 的 `MUTATIONS` 逐条对齐后更正）；
> **CI**（GitHub Actions，包 20+30+40 一起验）见 `FREEZE.md` §5.5；
> **环节1 首次合练**（共享设施 `verify/joint/`）已通过，40 侧的参与方式与两处修正见 §七末。
> **冻结基准、验证证据与变更策略**见 [`FREEZE.md`](FREEZE.md)。
> **依赖面**：包 30（存储抽象层）的 `storage.h` / `stfs_storage_layout.h` 与
> 包 20（兼容层与安全路径）的 `safepath.h` / `stfs_disk_layout.h`——
> 四者均已冻结，本包**只引用、不复制**。

---

## 一、怎么构建与验证

```bash
# 依赖：Python 3.8+ 与 zig（ZIG 环境变量 / PATH / <仓库根>/.tools/ziglang/）
# 需要 stfs.h：初始化 fs-api-design 子模块（git submodule update --init）
python 40-元数据引擎/build.py --clean       # 六阶段：编译/测试/UEFI/交叉链接/静态检查/双编译
python verify/run_all.py                     # 实现仓全部包一起验（20 + 30 + 40）
python 40-元数据引擎/verify_freeze.py        # 冻结前机械核验（需 meta 仓在场）
python 40-元数据引擎/mutate.py               # 变异测试（自查脚本，不属交付面）
```

六阶段与包 20/30 完全一致（共享库 `verify/stfs_pkg.py`）。本包的声明要点：

| 字段 | 取值 | 作用 |
| :--- | :--- | :--- |
| `includes` | `["30-存储抽象层", "20-兼容层与安全路径"]` | 直接 include 前序包的冻结头（依赖方向：低编号 → 高编号） |
| `link_only` | 包 30 的 4 个源 + 包 20 的 2 个源 | 测试要真跑存储层（簇读写/几何/位图）与 L4（扇区 IO/CRC32C/总账解析）；它们**不算本包交付面** |

---

## 二、文件清单（交付物映射）

| 文件 | 开发包要求的交付物 | 说明 |
| :--- | :--- | :--- |
| [`ledger.c`](ledger.c) | `ledger.c` | 总账读写与校验、主副降级判定、挂载/查询、引导属性探测、`INV-6` defrag 闸门、日志量**判定** |
| [`txn.c`](txn.c) | `txn.c` | 事务状态机、四种范围、暂存与提交、三类失败的区分与处置 |
| [`cow.c`](cow.c) | `cow.c` | 元数据对象读写/校验/回收，写时复制，**全包唯一的改动集提交路径** |
| [`snapshot.c`](snapshot.c) | `snapshot.c` | 快照（CoW、快照树、销毁纪律）、克隆（`FULL` / `COW`） |
| [`subvol.c`](subvol.c) | `subvol.c` | 子卷（独立命名空间）与归属纪律 |
| [`subject.c`](subject.c) | `subject.c` | 主体世代表、冻结、预算制增量转换、`gen_map`、可见版本读取 |
| [`test/`](test/) | `test/` | 错误注入设备（RAM 镜像 + 定向故障 + 写轨迹）+ `AC-40.*` 测试 |
| [`meta.h`](meta.h) | （新增） | 包内公共头：上下文、宿主回调、对外接口面 |
| [`meta_internal.h`](meta_internal.h) | （新增） | 包内共享：改动集 `stfs_meta_edit_t` 与提交、表访问、范围位图 |
| [`predict_internal.h`](predict_internal.h) | （新增，task-10） | 预测机接口/结构：16 流权重/PHT、目录块与 path-target、2×64KiB stage、写侧 hint |
| [`predict.c`](predict.c) | （新增，task-10） | 预测机实现：detector/perceptron/预算/目录块与 path-target/stage/写侧失效 |
| [`stfs_meta_layout.h`](stfs_meta_layout.h) | （新增） | **磁盘格式 v2 追加**：总账扩展、元数据对象、三张表（含静态锁定断言） |
| [`quota.c`](quota.c) | （新增，v1.9.0 能力位 `STFS_CAP_QUOTA`） | 配额：`quota_get`/`quota_set` + 硬限制闸门（`stfs_meta_quota_gate_write/_create`）；上限表在卷上下文（**不落盘**），用量按主体表 `obj_clusters` 现场派生 |
| [`build.py`](build.py) | （新增） | 构建 / 测试 / 静态检查一体脚本 |
| [`verify_freeze.py`](verify_freeze.py) | （新增） | 冻结前机械核验（与 `build.py` 共用一份 `SPEC`） |
| [`mutate.py`](mutate.py) | （新增） | 变异测试自查（注入定向缺陷，确认每条 AC 真能变红） |
| [`FREEZE.md`](FREEZE.md) | （新增） | 冻结记录：基准、证据、已知边界、冻结后变更策略 |

---

## 三、本层在分层中的位置

```
┌ 50 日志 / 60 跨文件区 / 70 分配 / 80 翻译层 ── 消费本包的主体与事务语义
├ 40 元数据引擎（本包） ── 总账、事务、CoW、快照、子卷、责任主体
└ 30 存储抽象层 ── 簇 ↔ LBA、簇头 CRC32C、坏道位图、设备管理
  └ 20 兼容层与安全路径（L4）── 扇区读写（硬性 100 ms 超时 + 快速重试 + 两段式失败）
```

**依赖面只经冻结接口**：

| 依赖 | 用途 |
| :--- | :--- |
| `safepath.h::stfs_safepath_v1_t::ledger_parse` | 总账 v1 前缀的**零分配固定偏移**解析（含包 20 的自愈式降级） |
| `safepath.h::sector_read / sector_write` | 总账区的扇区 IO（两段式写语义由本包消费，见 R-2） |
| `safepath.h::stfs_sp_crc32c()` | 总账扩展与元数据对象头的 CRC32C（**本体复用包 20**，不另写多项式） |
| `stfs_disk_layout.h` 常量 | 总账区/引导表/事件区/副总账推导（**不自建副本**） |
| `storage.h::stfs_st_cluster_read / cluster_write` | 元数据对象的**簇读写**（包 30 封簇头 CRC32C） |
| `storage.h::stfs_st_geometry_default()` | 簇空间的**唯一**推导（见 §五） |
| `storage.h::stfs_st_space_check / space_set_used` | `INV-8` 紧急保留闸门与"已用量由分配器回报" |
| `storage.h::bitmap_needs_rescan` | 位图可信前提的契约（见 §五） |
| `storage.h::stfs_st_shard_subject` | `BAD_SECTOR_SHARD` 主体的世代号权威在包 30（本包委派、不复制） |

> ⚠️ **只用 `storage.h` 第 1~14 节**（协同文件 `COORDINATION.md` §3）：第 15 节
> "包内共享"（`stfs_st_ctx_of` / `stfs_st_cluster_lba` / `stfs_st_write_allowed` /
> `stfs_st_sector_read|write` / `stfs_st_notify_event` / `stfs_st_bitmap_*`）**别包禁用**。
> 本包原先在 `stfs_meta_write_allowed()` 里调了 `stfs_st_write_allowed()`（越界），
> 现已改为从**公开打开标志**推导只读/写保护（语义等价，见 §六 R-12）。

**分配与回收不在本层**：本层只声明需要"一段连续簇"（`alloc_clusters`）与
"归还一段连续簇"（`free_clusters`）两个宿主回调，由包 70 提供实现。

---

## 四、磁盘格式（本包定义的部分）

总账 v1 前缀（104 B，B7 后）、引导文件表、事件区、分区固定偏移由包 20 定义并冻结，本包不改；
本包只追加**总账扩展记录**与**元数据对象**两样。

### 4.1 总账：v1 前缀 + v2 扩展（双槽）

```
总账区（512 个 512 B 扇区，起于 LBA 65536）
  ├ 扇区 0     : stfs_disk_ledger_t（v1 前缀，104 B，包 20 冻结；B7 后）
  ├ 扇区 1     : stfs_meta_ledger_ext_t 槽 0（288 B，本包；v5 尾追加已用簇位图快照指针）
  └ 扇区 2     : stfs_meta_ledger_ext_t 槽 1（288 B，本包）
副总账区同构（起始 LBA 由容量推导：(总扇区 / 2) & ~1023）
```

| 常量 | 值 | 说明 |
| :--- | ---: | :--- |
| `STFS_META_FORMAT_VERSION` | 5 | 本包格式版本（v5：总账扩展**尾追加**已用簇位图快照指针 264→288，v4 及更早字段偏移零动；旧卷 v3=248/v4=264 **如实拒挂** ⇒ `STFS_ERR_VERSION_MISMATCH`-5，不静默只读降级、不判 CORRUPT）。**task-237**：位图快照两种布局（头 `reserved0`=layout 码）——0 inline（单对象=头+位图字节，旧 v5 快照照读；新写只在头+位图 ≤ 一个簇载荷时用）/ 1 chunked（根对象=头+n×16 分块表，位图切成 n 个 kind=9 分块对象、每块 ≤128 簇；`head.bits_crc32c` 覆盖表字节、块字节 CRC 在表项 `reserved0`；128 MiB 以上卷触发，覆盖上限 ≈1 TiB@4 KiB）。旧卷迁移入口 `stfs_meta_ledger_migrate_v5`（工具 `tools/stfs_image migrate <img>`）。**task-248**：快路径相位 6 令牌=续扫位置（inline 全局位偏移 c / chunked 块号+块内位；页满在扫下一段前交令牌），续页只轻校验根对象+按需懒装块（逐块核 payload 长+块位图 CRC）⇒ max_extents=1 分页 1256→456 扇区（26 页，均 48.3→17.5/页） |
| `STFS_META_LEDGER_EXT_BYTES` | 288 | 扩展记录字节数（记录独占一扇区，保证单扇区原子写） |
| `STFS_META_LEDGER_EXT_SLOTS` | 2 | 扩展记录的双缓冲槽数（**半写窗口自动回滚**，见 R-3） |
| `STFS_META_LABEL_BYTES` | 64 | 卷标（UTF-8，NUL 终止） |
| `STFS_META_OBJ_ID_FIRST` | 1 | v3 对象身份 ID 起始值（0=root/无效保留；单调、不复用、不 wrap） |
| `STFS_META_NAME_BYTES` | 255 | 快照名 / 子卷名（定长字节域，NUL 填充；容量 16→12 见下） |
| `STFS_META_DIRENT_NAME_BYTES` | 765 | 目录项名字上限（255 个 UTF-16 code unit 的最坏 UTF-8 展开；非 BMP 记 2 单元） |
| `STFS_META_SNAPSHOT_ENTRY_BYTES` / `SUBVOL_ENTRY_BYTES` | 320 / 312 | 名字 255 B 后的定长条目；容量 12 条/簇（12×320+24=3864 ≤ 4088） |
| `STFS_META_JOURNAL_LIMIT_PERMYRIAD` | 100 | 日志区总量上限 = 分区容量 1%（万分比整数，禁浮点） |
| `STFS_META_PERMYRIAD_BASE` | 10000 | 万分比基数 |
| `STFS_META_CHECKPOINT_MIN_SECONDS` / `MAX` | 1800 / 3600 | 检查点间隔窗口（30–60 min）的另一条触发线 |

| 结构 | 大小 | CRC32C 覆盖 | 关键点 |
| :--- | ---: | :--- | :--- |
| `stfs_meta_ledger_ext_t` | 288 B | `[0, 256)` + `crc32c_tail` `[0, 280)` | 交叉校验三件套 + 表指针 + 卷标识 + 计数；v5 尾追加 used_bitmap_cluster/clusters（@264/@272） |

**为什么要扩展记录，而不是把字段接在 104 B 结构体尾部**：v1 前缀的 CRC32C 覆盖
`[0, 100)`（`offsetof(crc32c)`，B7 后），**冻结不可改**；追加在同一结构体尾部的字段
**不被任何校验和覆盖**——那是一个静默失守的校验盲区。故扩展自成一记录：
自带魔数、版本、自描述尺寸与独立 CRC32C。

**一致性锚点（本包最容易出错处）**：两份记录各自 CRC 自洽**不代表它们属于同一次提交**。
故扩展带 `txn_id` / `cluster_size` / `root_log_cluster` 三个交叉字段，与 v1 前缀逐项相符
才被采信；不符即判"该副本不完整"，改挑另一份副本或另一个槽。

### 4.2 元数据对象

```
对象内容 = 首簇载荷的 [头 72 B][载荷 …] 连续跨簇：

  簇 i 载荷（payload_bytes = 簇大小 − 8，簇头 CRC 由包 30 维护）
  ┌────────────┬────────────┬────────────┐
  │ 对象头 72B │  载荷 …    │   载荷 …   │
  └────────────┴────────────┴────────────┘
```

| 常量 | 值 | 说明 |
| :--- | ---: | :--- |
| `STFS_META_OBJECT_HEAD_BYTES` | 72 | 对象头字节数（CRC32C 覆盖 `[0, 68)`） |
| `STFS_META_OBJECT_MAX_CLUSTERS` | 2 | 单对象簇数上限（v1；决定调用方内存公式，见 R-11） |

**校验分工（分层，不重复也不留盲区）**：载荷由包 30 的每簇簇头 CRC32C 覆盖
（`INV-4`：本层不碰簇头），对象头由本包的 `crc32c` 覆盖 `[0, 68)`。
"载荷要不要校验"因此**不是**一个可选项，也就不存在"关掉校验"的路径。

**为什么对象要求连续簇**：对象头不带簇链（否则头要变长、链本身也要 CoW）；
连续区间让"对象 = 起始簇 + 簇数"，也顺带满足机械盘的顺序落盘取向。
分配器（包 70）必须给出连续区间——这是 `alloc_clusters` 回调的显式契约。

### 4.3 三张元数据表

表容器头（48 B）位于对象载荷起始；表内容 = 容器头 + 定长条目数组：

| 表 | 常量 | 值 | 条目结构 | 字节 |
| :--- | :--- | ---: | :--- | ---: |
| 主体表 | `STFS_META_SUBJECT_CAPACITY` / `STFS_META_SUBJECT_ENTRY_BYTES` / `STFS_META_SUBJECT_TABLE_CLUSTERS` | **4096** / 128 / 1（空表） | `stfs_meta_subject_entry_t` | 128 |
| 快照表 | `STFS_META_SNAPSHOT_CAPACITY` / `STFS_META_SNAPSHOT_ENTRY_BYTES` | 16 / 96 | `stfs_meta_snapshot_entry_t` | 96 |
| 子卷表 | `STFS_META_SUBVOL_CAPACITY` / `STFS_META_SUBVOL_ENTRY_BYTES` | 16 / 88 | `stfs_meta_subvol_entry_t` | 88 |
| （容器头） | `stfs_meta_table_head_t` / `STFS_META_TABLE_HEAD_BYTES` | — / **48** | 魔数/版本/种类/计数/容量/代次/next_id | 48 |

**表对象的簇数（本包格式 v2 追加，容量批次）**：

| 常量 | 值 | 说明 |
| :--- | ---: | :--- |
| `STFS_META_OBJECT_MAX_CLUSTERS` | **128** | 单个元数据对象的簇数上限（原 2 ⇒ 表只能单簇） |
| `STFS_META_SUBJECT_TABLE_FULL_CLUSTERS` | **129** | 满容量主体表所需簇数（48 + 4096×128 + 72 = 524 408 B ÷ 4088 B） |

**载荷长度按 `count` 编码（不是"整表容量"）**：

```
写入（cow.c::edit_table_payload_len）：payload_len = 48 + count × entry_bytes
读取（cow.c::stfs_meta_table_head_check）：
    48 + count × entry_bytes  ≤  payload_len  ≤  48 + capacity × entry_bytes
    且 (payload_len − 48) % entry_bytes == 0
```

- `capacity`（主体表 **4096**、快照/子卷表 16）是**行数权威**：与常量不符一律 `CORRUPT`，
  绝不"能读多少算多少"；
- 长度下界拦住"截断"（少一条已用条目 ⇒ `CORRUPT`），上界保留对**旧编码**（整表容量）
  的向后兼容；余数非零 ⇒ 长度被绕过 ⇒ `CORRUPT`；
- 为什么要按 `count` 编码：镜像按容量定长（主体表 4096 条 = `STFS_META_SUBJECT_MIRROR_BYTES(4096)` = 524 408 B ≈ 512 KB），若每次都整表落盘，
  则"每登记一个主体"都要写这 ~512 KB，在只擦不回收的宿主分配器上按 O(N²) 吃卷空间。
  按已用前缀编码后，第 N 个对象时一次提交只写 ≈ N×128 B。
- **主体表可以跨簇**（1..121 簇，连续区间），因为它仍然是"一个 `STFS_META_OBJ_SUBJECT_TABLE`
  对象"——**不需要**给对象头加簇链：`ext.subject_table_clusters` 逐次如实记录实际簇数。
  快照表 / 子卷表仍稳定放得进单簇（1536 B / 1408 B ≤ 4088 B）。
- 表容器自己不带 CRC32C：它整体是某个对象的载荷，已由"对象头 CRC + 包 30 簇头 CRC"覆盖，
  再叠一层就是重复。
- **代价（如实记）**：`STFS_META_OBJ_SCRATCH_BYTES` = 523 264 B、
  `STFS_META_STAGE_BYTES` = 2 616 320 B（4 KiB 簇）；`stfs_meta_context_t` 现为
  107,336 B（POD 前缀 3,240 B + 不透明尾部 104,096 B；主体表行镜像由调用方给或取暂存槽；
  task-210 COMMIT-GROUP 把尾部从 93,184 → 104,096，+10,912 B = 组提交状态，见 `meta_internal.h`）。
  4096 这个数因此是**内存/栈**定的，不是磁盘定的；再往上抬要先解除"镜像内嵌"
  这条结构约束（见 §六 R-14）。

**主体表条目为什么有 `handed_over`**：`stfs_subject_query_result_t::handed_over`
是"已实际移交"的判据，而"越半数是**资格**、完成才是**执行**"这两件事必须能分开回答
（§6 移交裁定）；只看世代号分不出"移交完成"与"另有变更"。故它必须落盘。

---

## 五、几何、簇空间与 `needs_rescan` 契约

**簇空间只有一份推导**：冻结的总账 v1 里没有"数据区起始"字段，v1 的事实约定就是
包 40/70 **都按 `stfs_st_geometry_default()`** 解释总账里的簇号
（`checkpoint_cluster` / `root_log_cluster` / `crossfile_start_cluster`）。
本包因此**不在总账里放第二份几何权威**，只做两件事：

1. 把总账记载的 `cluster_size` 填进 `stfs_st_geometry_t.cluster_size`，
   并保持 `segment_count = 0`（交给包 30 用那一份推导补段表）；
2. 打开存储层后**核对** `storage.geometry.cluster_size == 总账 cluster_size`，
   不符即 `INVALID_ARG`（调用方声明与总账矛盾时不留"按谁算"的解释空间）。

要按卷配置数据区起点，属**格式 v2 议题**（需在 API/账本层补字段），不在 40/70 各自发明。

**两个由本包确立、供包 70 引用的约定**：

| 约定 | 内容 |
| :--- | :--- |
| 簇号 0 | 是"**无对象**"哨兵（主体表 `obj_cluster == 0` 表示该主体暂无对象）。数据区首簇因此不用于元数据分配，测试分配器从簇 1 起分配。 |
| `bitmap_needs_rescan` | 为 1 时位图**不可信**（包 30 README §四）。本包把它如实搬到 `stfs_meta_volume_status_t`（`bitmap_needs_rescan` / `bitmap_trusted`），并在 `STFS_META_OPEN_RESCAN_BITMAP` 下于挂载期跑完一轮 `stfs_st_bad_sector_scan()`；**绝不把"需要重扫"当作"没有坏道"**。 |

---

## 六、实现决策记录

### R-1 总账走 L4 的固定偏移路径，元数据走包 30 的簇读写

总账在**固定 LBA**、不在簇空间，且必须能被固件环境（零分配、无分配器、无日志重放）
解析（开发包 40 关键设计点 1）。故本层经包 20 的 `sector_read/sector_write` 与
`ledger_parse` 访问它；元数据对象与三张表才走包 30 的簇读写。
**两条路径不混用**：总账不按簇寻址，对象不按 LBA 寻址。

### R-2 两段式写语义的消费规则（与包 30 R-5 同一张表）

| L4 返回 | 本层判定 | 记账 |
| :--- | :--- | :--- |
| `STFS_OK` | 写已生效 | — |
| `QUICK_RETRY_DONE`（负值） | **写已生效**（只表示"声明了重试"） | `out_retry` |
| `EVENT_LOG_EXHAUSTED` / `APPEND_UNCERTAIN` | 写已生效但补充未登记 | `out_gap` |
| 其余 | 未生效或"可能写了一半" | 原样上抛（三类失败由此区分） |

**防双写铁律**：除"两次均失败"外任何返回下都不得重发同一写请求——本层从不重发。

### R-3 提交点 = 主总账 v1 写入；扩展先写、且用双槽

提交顺序（每一步的顺序都有理由）：

```
1. 写新对象（CoW 到新簇）        ← 没有任何指针指向它们：不可见
2. 写新主体表对象                ← "主体 → 对象"指针在镜像里已换新
3. 写主总账扩展（**另一个槽**）  ← 此刻主总账 v1 还是旧的 ⇒ 装载时按 v1 的
                                    txn_id 挑槽，必然挑到旧扩展 ⇒ 自动回滚
4. 写主总账 v1                   ← **提交点**：可见性在此翻转
5. 写副总账（扩展 → v1）         ← 跟随；失败即"副总账落后"（可见、可修复）
6. 回收旧版本簇（有快照则记孤儿）
```

**双槽是"不需要恢复代码"的关键**：扩展的 CRC32C 只保护自己，无法与 v1 前缀
构成一次原子写。单槽时"扩展已写、v1 未写"会把旧扩展覆盖掉，回滚所需的旧表指针
随之丢失；两个槽让旧扩展始终还在，于是半写窗口**自动回滚**。

**降级必须可见**：包 20 的 `ledger_parse` 是自愈式降级（主总账坏 → 直接用副总账并返回
`STFS_OK` + `from_secondary`）。本层把它**显式化**为 `STFS_ERR_LEDGER_PRIMARY_CORRUPT`
（`out` 在降级码下同样有效），并要求调用方用 `STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY`
**显式同意**降级挂载——不静默降级，也不假装主总账还好。

### R-4 全包唯一的落盘路径：改动集与它的阶段顺序

`stfs_meta_edit_commit()` 是**唯一**把新元数据版本落盘的地方（用户事务、快照/子卷表、
主体转换、挂载期建表全部走它）。阶段顺序（改错顺序就是破坏原子性）：

| 阶段 | 做什么 | 为什么在这个位置 |
| :--- | :--- | :--- |
| A | 应用主体更新（登记 + 世代递增），**预检后全做或全不做** | 镜像改动必须原子：内存里的半新半旧比盘上的半写更难发现 |
| A2a | 为用户对象分配新簇 | 分配必须早于"写"，且分配与写分离，重试可复用已分配的簇 |
| A3 | 镜像里换"主体 → 对象"指针 | 主体表内容要含新指针，故必须早于组装 |
| B | 组装镜像来源的对象（三张表） | 表的簇数到这步才知道 |
| A2b | 为镜像对象分配新簇 | 同上（因此分配分两次调用，规则只有一条） |
| C | 写新对象（含认领式指针） | 此刻仍无人引用 ⇒ 不可见 |
| C2 | 下发一次持久化屏障 | 钉住"先数据、后提交点"：设备可重排**两次屏障之间**的写（B9，见 R-16） |
| D | 写总账（提交点） | 可见性翻转 |
| E | 回收旧版本簇 / 记孤儿 | 提交之后才能判断旧版本能否回收 |

### R-5 世代号纪律（三条，AC-40.3/40.4 直接钉住）

1. 世代号**只在权威性变更时递增**，且 **0 是非法值**（首登记即 1）；
2. **一次提交里同一主体只递增一次**（去重）→ `affected` 因此"不多不少"；
3. 只有改动集**显式点名**的主体才进 `affected`——**绝不**顺手递增 VOLUME。
   `VOLUME` 只在"整卷结构变更"（建表、建/销快照、建/销子卷、`STRUCTURAL` 范围）时递增。

`BAD_SECTOR_SHARD` 主体的世代号**委派**给包 30（它是位图的权威）：本包不另存一份，
因而不会与位图的实际状态不一致。

### R-6 冻结与预算制转换：游标必须落盘

- 冻结：`state = FROZEN`，新写入返回 `STFS_ERR_SUBJECT_FROZEN`（**不得静默接受**）。
  冻结**不递增任何世代**（内容没有权威性变更）；目标身份可为"全 0 = 只能整体丢弃"。
- 转换：每次推进以一次"主体表 + 总账"的原子提交收尾 ⇒ **断点跨挂载存续**。
  代价是每次多写一个表对象，换来的是"重挂载后从断点续作"（AC-40.7 正面钉住）。
- **世代号在转换完成时递增目标主体**，不在越线时递增；`handed_over` 只记在目标身上。
- 目标簇先分配、逐簇搬（`stfs_st_cluster_read/write`）；失败时镜像回滚，目标簇
  未被任何指针引用 ⇒ "中断即没发生过"，重入后结果一致。

### R-7 快照是 CoW：不复制数据；引用计数归包 70

快照条目记下"快照时刻的元数据根对象"（`root_cluster`）。此后所有改写走 CoW 到新簇，
旧簇对快照始终有效——这就是"空间增量 ≈ 元数据量"（AC-40.8）的来源。
`parent` 构成快照树：**有子节点不允许销毁**（否则父子关系静默悬空）。
`FULL` / `COW` 克隆的空间行为在同一接口上可对照（全量拷贝 vs 共享 extent）。

**旧版本簇的回收**：本层**不算引用计数**（那是包 70 的职责）。无活跃快照时立即
归还宿主；有快照时只把簇数计入 `orphan_clusters`（可见、可观测）——宁可少回收，
不可错回收。

### R-8 三类失败的处置（含"不确定"的镜像纪律）

| 注入/返回 | 本层处置 | 事务状态 |
| :--- | :--- | :--- |
| `STFS_ERR_TIMEOUT`（数据未写入） | **可重试**：重同步镜像，已分配/已写的新簇保留待重试复用 | 保持 `BEGUN` |
| `STFS_ERR_CORRUPT`（可能写了一半） | 靠 CRC32C 识别并丢弃：重同步镜像，提交未生效 | `ABORTED` |
| `STFS_ERR_INTEGRITY_UNCERTAIN` | **不可重试**（重试会制造第二次不确定）；再次提交/回滚都被拒绝 | `UNCERTAIN` |

**"不确定"时镜像仍回到盘上可见状态**：不确定的是"是否已写入"，而"谁可见"不能跟着
一起不确定——否则读者会在同一份上下文里看到一个从未提交过的版本。

### R-9 包内接口比顶层 ABI 多一个卷句柄（一处未定项的显式处置）

`stfs_api_v1_t::txn_commit` 只接收 `stfs_txn_id_t`（无卷句柄），要按 id 反查上下文
就需要一个全局的 id → 卷 登记表；那属于**未定**的会话/并发模型（`10-公共约定` §10），
且 `INV-3` 明确禁止分层内部持有注册表。故本包的 `stfs_meta_txn_commit` /
`stfs_meta_txn_abort` **显式带卷句柄**，装配层（80/A0）补一张登记即可。
本包不发明全局状态，也不假装自己解决了未定项。

> **2026-12-31（R-12 D3 / task-27，v1.35.0）：API 旧无卷形态已退休（v1.35.0）。**
> 同机/同镜像/同卷实测旧形态（经 `stfs_meta_txn_volume` 反查）与 `_ex` 的 commit 耗时差
> 0~0.1us ≤ 噪声界（同形态极差 0.1~0.4us），io-count 一致（wr=4/rd=0）⇒ 无可测省时价值。
> ABI 槽位保留（`txn_commit`/`txn_abort` 恒回 `STFS_ERR_NOT_SUPPORTED`，不改事务状态），
> 契约标「v1.35.0 退休」；本包已删除登记表/反查面（`g_txn_reg`、`stfs_meta_txn_reg_attach/detach`、
> `stfs_meta_txn_volume`、`led_txn_reg_note` 及 ledger 的 attach/detach 调用）。
> **保留**按卷接口 `stfs_meta_txn_commit` / `stfs_meta_txn_abort`（`txn_commit_ex`/`txn_abort_ex` 在用）。

### R-10 自查中查实的缺陷：转换游标 off-by-one

**缺陷**：逐簇搬的循环里用 `e->cursor + i` 取源/目标簇，而 `e->cursor` 在循环内
递增——于是"一次做完"（budget ≥ 簇数）会写到**错位**的簇上，而"分几次做完"
（每次 1 簇）反而正确。

**被谁抓到**：AC-40.7 的**等价性断言**（"分次做完"与"一次做完"结果必须一致）。
分工序的用例全绿、一次性用例全绿，只有把两条路径放在一起比才暴露——
这是"新增对照用例"而不是"跑绿即收工"的价值。

**修正**：起点只取一次（`pos = e->cursor`），循环用 `pos + i`，循环末尾统一
`e->cursor = pos + steps`。

### R-11 调用方需要提供的内存（零分配纪律的显式代价）

| 缓冲 | 公式 | 4 KiB 簇时 |
| :--- | :--- | ---: |
| `stage_memory` | `STFS_META_STAGE_SLOTS × 单对象簇数 × payload_bytes`（5 × 2 × 4088） | 40880 B |
| `obj_scratch` | `STFS_META_OBJECT_MAX_CLUSTERS × payload_bytes` | 8176 B |
| `storage.cluster_scratch` / `storage.cache_memory` | 包 30 的要求 | 4096 B + 8192 B |

暂存槽 = 用户槽 2 + 内部槽 3（主体表 / 快照表 / 子卷表各一个，**互不重叠**：
重叠就会互相覆盖内容）。`INV-2` 下没有"偷偷分配"的兜底，缺内存即明确失败。

### R-12 只调用包 30 的公开面，只读/写保护从**公开标志**推导

协同文件 `COORDINATION.md` §3 规定：`storage.h` **第 15 节（包内共享）别包禁用**，
外部只用第 1~14 节。本包原先在 `stfs_meta_write_allowed()` 里调用
`stfs_st_write_allowed()`（第 15 节）——**越界**，已修：

```
只读        ← STFS_ST_OPEN_READ_ONLY 打开标志（本包自己传入，公开常量）
宿主写保护  ← STFS_ST_OPEN_DEVICE_WRITE_PROTECTED 打开标志
```

二者与包 30 内部字段**语义一致**（包 30 的 `read_only` / `write_protected` 正是由这两个
公开标志决定的；设备侧的写保护仍由包 30 的写路径返回 `DEVICE_WRITE_PROTECTED`）。
这样"跨包只用公开面"就不再依赖口头约定，而是**代码里只有公开符号**。

### R-13 失败位置必须上浮（U2 / 合练 J6-a 的 40 侧那半）

数据簇的簇头 CRC 由包 30 校验；失败时它在 `stfs_st_io_result_t` 里回报
`bad_cluster`（簇号）与 `bad_lba`（LBA）。本层若只回一个"读失败"，上层（50 的修复、
B0 的只读诊断）就无法定位该处理哪一块。故新增**加性**入口：

```c
stfs_meta_object_load_reported(ctx, cluster, clusters, kind, &head, &payload, &io);
```

原 `stfs_meta_object_load()` 变为它的薄包装（`out_io = NULL`），**同一实现、不复制路径**；
签名不变，合练基座无须改动。40 侧测试钉住：篡改载荷不重封 → `CORRUPT` +
`io.bad_cluster == 该簇` + `io.bad_lba == 该簇 LBA` + 计数可见。

### R-14 容量批次：破除"整卷 30 个对象"的硬上限

**现象（实测）**：真盘验收报告记载"整卷对象数 = **30**（第 31 个 `NO_SPACE`）"。
根因不在分配器，而在**表容量档位**：`STFS_META_SUBJECT_CAPACITY = 32`，减去内部主体
（`VOLUME`）即 31；主体表又是"单簇对象"（`STFS_META_OBJECT_MAX_CLUSTERS = 2`，
单簇载荷 4088 B 只放得下 **31** 条 128 B 条目（= 4088 ÷ 128 下取整；B7 前为 34 条 120 B））
⇒ 卷在"能装对象"这一点上不可用。

**按文档实现**（不发明格式）：`stfs_meta_layout.h` 早已把"表容量档位"和
"单对象簇数上限"写成显式常量，且 `开发包 40 / 交接报告 40` §4 明确规定：
**表容量档位（主体 32 / 快照 16 / 子卷 16 / 单对象 2 簇）改动 ＝ 布局变更，必须走对齐批次**
（命中时 `verify_freeze.py` 的格式常量表与 `AC-40.8` 空间核算同步重算）。
本批次正是那个"对齐批次"，因此做法是把档位常量抬上去、并让读取侧按新档位核验，
**不新增任何盘上字段**：

| 改动 | 位置 | 依据 |
| :--- | :--- | :--- |
| `STFS_META_SUBJECT_CAPACITY` 32 → **4096** | `stfs_meta_layout.h` | 表容量档位（对齐批次） |
| `STFS_META_OBJECT_MAX_CLUSTERS` 2 → **128** | 同上 | 单对象簇数档位；121 簇装下满容量主体表 |
| 表载荷**按 `count` 编码**（下界=已用、上界=容量） | `cow.c` | 对象头 `payload_len` + 表头 `count/capacity` 都是既定字段，未新增字节 |
| 表装载接受"已用前缀"载荷（其余槽位归零） | `ledger.c` | 同上；旧编码（整表）仍被接受（向后兼容） |

**为什么不做簇链**：`README §4.2` 与实现都规定"对象 = 起始簇 + 簇数"的**连续区间**，
对象头不带簇链（否则头要变长、链本身还要 CoW）；总账扩展里的
`subject_table_clusters` 本来就是为"表对象跨簇"准备的字段。抬档位即可，**无需新格式**，
`B0`/`80`/`D0` 读者看到的仍是同一个 `STFS_META_OBJ_SUBJECT_TABLE` 对象。

**上限由什么定**：不再由磁盘定，而由"调用方上下文体积"定——
`stfs_meta_context_t` 的主体表/分片链镜像现在不透明尾部（`meta_internal.h` 的
`stfs_meta_ctx_internal_t`），公开头只暴露 POD 前缀 + `opaque[104096]`（`sizeof` 实测
107,336 B = 3,240 B 前缀 + 104,096 B 尾部）。测试夹具与 `tools/stfs_use.c` 都把上下文放在**栈**上，
故再往上抬（≥8192）会把"栈溢出"变成新的上限。**要"近乎无限"必须先解除"镜像内嵌"**：
把 `subject_table` 改为调用方提供的指针/分片链，或让表分片常驻内存之外——
这是**下一批次**的结构改动，本批不做、也不假装做了。

**目录侧同批**：单目录条目上限（实测 4 条）由**目录簇块链**（`STFS_META_DIR_*`，
`meta.h` 第 10 节追加）解决，与本节的表档位相互独立，但**依赖同一件事**：
目录的每个扩展块是**独立主体**（`FOLDER_LOG` 的续建子项），因此"一卷能装多少条目"
受主体表容量约束——本批次把 32 抬到 4096 正是它可用的前提。

### R-15 目录链：拆掉"64 块 = 256 条"封顶；枚举以**块边界为页边界**

**拆除的第二个硬上限**：中间版本的 `STFS_META_DIR_MAX_CHUNKS = 64`
（4 属性槽/块 ⇒ 单目录 256 条封顶）连同常量一起删除。链长现在只由"盘上还能分配出
多少元数据对象"决定，唯一防呆界限是**卷总簇数**（`dir_chain_manifest` 现场取
`ctx->storage.cluster_count`），并要求链指针**严格递增**（回环/自指 ⇒ `STFS_ERR_CORRUPT`）。
实测（`test/test_capacity.c` 的 `[cap-8]`）：单目录 **300 条 = 75 块**建成、
全链枚举 300 条且名字互不重复；链指针越界 `0xFFFFFFF0` / 自指 ⇒ `CORRUPT`，
复原后链首链尾仍可达（负对照可逆）。

**枚举语义（必须写清，否则调用方会读到空名）**：`stfs_dir_entry_t::name` 是**借用指针**，
而 40 的任何一次对象读都会把整簇写进 `ctx->obj_scratch`（主体表对象上百簇）。
所以本实现把**块边界当页边界**：一次 `stfs_meta_dir_enum` 只返回**一个块**的条目，
跨块用 `cursor.more` 续读；名字有效期与既有约定一致（"下一次同卷调用之前"）。
本轮踩过并已记录的两个坑：① 名字偏移不能用"进入 `next` 之前的游标"（`next` 会跳过墓碑，
前一条是墓碑时读到的是墓碑记录 ⇒ 空名/串名）；② 把名字拷到 `obj_scratch` 尾部"自留地"
**不可靠**（会被后续对象读冲掉，实测一页 4 条里 3 条为空），故不做跨块大页。

**调用方代价（如实记录）**：每块 4 槽 ⇒ 每页至多 4 条，工具侧枚举页数护栏相应从 64 提到
`USE_ENUM_PAGES = 4096`（旧值只能看到 256 条 = 少看）。要让"每页条目数"回到百量级，
需要把属性槽区按载荷比例放大（152 B/槽 vs 条目 ~60 B，当前 608 B 属性区只养得起 4 条）——
属**布局变更**，同批不做。

### R-16 提交链屏障：先数据、后提交点；**默认开**（B9）

阶段 C 与 D 之间新增 **C2**：在下发提交点记录之前下发一次持久化屏障
（`stfs_st_flush(ctx->storage_handle, 1, ...)`）。理由就是 R-4 里 C→D 的那条顺序：

* 提交点记录一旦落盘就**指向**阶段 C 刚写的对象；
* 设备可以自由重排**两次屏障之间**的写 ⇒ 没有 C2 时，"提交点先到、对象后到"是合法行为，
  崩在这里会得到一个**提交可见、内容是空洞/旧版**的元数据；
* 加一次屏障把这层顺序钉死：**先数据、后提交点**。

代价与摊薄（如实记录）：

* **每次提交恰好一次**屏障——屏障在阶段 C 的循环**之外**，N 个对象合并成一次
  ⇒ 不随对象数增长；只换世代不写对象的提交也是一次。判据只看"本次要不要写提交点记录"
  （`ledger_dirty`），**不**做"本次写没写新对象"的依赖分析：重试路径会复用上一趟已写好的簇
  （`o->written != 0` ⇒ 阶段 C 跳过写），按它判依赖会在"上一趟屏障失败"时漏掉屏障。
* 无屏障原语的设备：`stfs_st_flush` 如实回报 `device_barrier = 0`（脏位图分片仍会落盘），
  本层**不假装**屏障已下发；提交照常成功（可见地降级）。
* 屏障失败 ⇒ **不写提交点记录**：提交点根本没落，事务保持未提交并如实上抛
  （由 `txn.c` 按错误分类处置），而不是"提交了但顺序没保证"。
* 关法只有一种：挂载标志 `STFS_META_OPEN_NO_COMMIT_BARRIER`（包内标志，见 `meta.h`）。
  关掉即在可重排设备上失去该顺序保证——**显式开关**，不是静默降级。

同时修掉一处**真缺陷**：`txn.c` 在 `sync != 0` 时把 `NULL` 传给 `stfs_meta_volume_flush`
（`stfs_st_flush` 明确拒 NULL ⇒ `INVALID_ARG`）。后果不是"少一个结果"，而是**每次
`sync != 0` 的提交都在提交已生效之后返回 `INVALID_ARG`**：屏障从未下发，调用方却看到失败。
现在给出实参并把结果如实上抛；`sync` 原样透传给设备屏障（力度由调用方给，本层不篡改）。

取证（`test/test_main.c::test_commit_chain_barrier`，把宿主的屏障回调当探针）：
`sync=0` 的提交也恰好调用 1 次屏障、回调时设备**已写**新对象而**尚未写**提交点（顺序断言）、
`sync=2` 时回调收到 2、无原语时回调 0 次且提交成功、一次性注入屏障失败 ⇒ 返回
`STFS_ERR_TIMEOUT` 且读者仍见上一版、同一事务重试那一趟**仍下发**屏障、
带 `NO_COMMIT_BARRIER` 挂载时回调 0 次。

### R-17 多簇对象写：K 次调用 → 1 次**范围调用**（B9；收益如实分层）

`stfs_meta_object_write_prepared` 原来对 K 簇逐簇调 `stfs_st_cluster_write`（K 次公开调用）。
现在改为**一次** `stfs_st_write`，偏移 `cluster * payload_bytes`、长度 `K * payload_bytes`
（加性防溢出闸门：`K * payload_bytes > UINT32_MAX` 时如实拒 `INVALID_ARG`，宽度假设不成立就不写）。

**收益要说清是哪一层**（免得把"调用变少"读成"设备写变少"）：

* **调用/往返次数 K → 1**（K 上限 `STFS_META_OBJECT_MAX_CLUSTERS = 128`）：少的是本层到包 30
  的公开调用次数与随之的入参校验、错误分类、路径查找开销。
* **设备 IO 条数不变，仍是每簇一次**：包 30 的公开面里整簇写（`len == payload_bytes`）走
  `st_write_cluster_span` 快路（memcpy + 封簇头 + 一次多扇区写，**不读**），范围写在内部同样按
  簇推进。下界在包 30，不在本层——**本层不假装**聚合把设备写也压掉了。
* 要真正减少设备写条数，需要包 30 新增"连续多簇一次设备写"的**公开**入口（例如把
  `st_write_cluster_span` 的连续多簇形态开放出来）；这是**提案**，本层不替它发明入口，
  也不去碰它的包内共享面（R-1/R-2 的纪律）。
* **为什么不用 `stfs_st_batch_run`**（手边就有批量入口）：它整批推进包 30 的 `commit_seq`
  并累加 `batches_committed` ⇒ 在**本层提交点（总账写入）之前**替 30 宣告"已提交"，等于谎报提交。
  范围写没有这类副作用，错误分类与逐簇写一致（终局错误仍由包 30 分类）。想用批量入口，
  得先有"不推进环序号"的那一档语义（同属提案）。
* 顺序与可见性**不变**：仍是阶段 C 写对象 → **C2 屏障** → D 总账提交点；失败仍是"对象未落
  ⇒ 不写提交点"。

取证（`test/test_main.c::test_object_write_span`，K=2 的 5000 B 对象）：
设备写**恰 K 次**（与聚合前同值）、设备读 **0 次**（无读-改-写）、
`mctx.storage.stats.cluster_writes` 精确 **+K**（该计数只在包 30 的**范围写**路径
`st_write_range` 里推进，旧的逐簇入口 `stfs_st_cluster_write` 不推进它 ⇒ 这条正是
"走的确实是聚合后那条路"的机器证据），写后整对象读回：簇数一致、**载荷逐字节一致**。

### R-18 版本/特性不认识 ⇒ **只读降级挂载**，绝不把整卷拒掉（REV:2026-12-02-2）

**现场（2026-12-02，真卷）**：卷是正常格式化的 StFS 卷、**只读挂载完全正常**（dir 能列）；
一让驱动带建表位做"可写首开"，`volume_open` 回 `-4 (NOT_SUPPORTED)` ⇒ 驱动降级为只读重开
⇒ **这次重开也失败** ⇒ 卷完全挂不上（dir 报"此卷不包含可识别的文件系统"）。
成因有两层，两层都修了：

1. **10 层的粘性位**（包 05 修，单独一个提交）：装配层原来只做
   `ctx->flags |= STFS_META_OPEN_INIT_TABLES`、**从不清位**，而 `ctx->flags` 是**调用方的存储**、
   跨 open/close 存活 ⇒ 一次"可写首开"把建表位永久粘在 ctx 上 ⇒ 后续每次"退回只读"的打开在
   本包眼里仍是"可写 + 建表" ⇒ 同一条失败原样重演。
2. **本包的挂载语义**（本提交）：`stfs_meta_volume_open` = 薄包装 + `meta_volume_open_once`。
   先按调用方请求原样开一次；若失败且返回码属**版本/特性类**（`NOT_SUPPORTED` /
   `VERSION_MISMATCH`）、且调用方本来没要求只读 ⇒ **用显式只读 + 不建表再开一次**；
   只读这次成功即**挂载成功**并记 `degrade_reason`；只读也失败则**回原来那个错误**
   （根因在写侧，不要把"读不了"说成"写不了"）。
   只对这两类返回码降级：设备/几何/参数/句柄/租约冲突一律原样上浮——"退只读也没用"的错误
   吞掉只会把根因藏起来。

**两条降级原因**（`stfs_meta_volume_status_t::degrade_reason`，复用原 `reserved0`，**布局不变**）：

| 值 | 常量 | 含义 |
| ---: | :--- | :--- |
| 0 | `STFS_META_DEGRADE_NONE` | 未降级 |
| 1 | `STFS_META_DEGRADE_FORMAT_MINOR_LEGACY` | **保留、今天打不出来**（REV:2026-12-02-3）：旧 `format_minor` 现在装载时直接 `NOT_SUPPORTED`，不再降级只读。编号不复用（数值已进历史证据） |
| 2 | `STFS_META_DEGRADE_INIT_TABLES_FAILED` | 建表路径失败（`NOT_SUPPORTED`/`VERSION_MISMATCH`）⇒ 只读挂上 |
| 3 | `STFS_META_DEGRADE_VERSION_UNKNOWN` | **已接线**（REV:2026-12-02-4）：盘上总账 `version > STFS_DISK_FORMAT_VERSION` ⇒ 结构照读、**只读挂载**、记本位。这是**唯一**的向后预留。⚠️ 边界：只覆盖总账 v1 前缀；若将来那版连扩展记录版本也换，扩展会被判不可用 ⇒ 卷仍挂上但 `tables_present = 0`，`dir` 如实回 `RECOVERY_REQUIRED` |

**公开面怎么读**：`stfs_volume_info_t::vol_attrs & STFS_VOLATTR_READ_ONLY_MOUNTED`（"这一次是只读"），
配合 `degrade_reason` 区分**用户要求只读**与**因为不认识而降级只读**。

**R9①「不许拒绝挂载」的限定**（REV:2026-12-02-3）：这条只对**本格式**的卷成立 —— 能读就读、坏了就标，不得因不完美而拒挂载。对**不本格式**的卷（已退役的 v1、旧 `format_minor`）**如实拒收**：回 `NOT_SUPPORTED`，**不是 `CORRUPT`** —— 「我不认识这个格式」与「这个卷坏了」是两件事，混成一码会把用户和排查者一起带偏。

**为什么 `file_query_by_id` 的旧卷闸门仍然回 `NOT_SUPPORTED`**：反向指针在旧卷上**不存在**，
编一个"查到了"就是给调用方假 attrs——比"查不了"更坏。卷要能挂上（已做到），这一条查询要如实
说"查不了"。

**失败路径顺手修的一条自伤**：5b 段取到写租约之后的失败点（装载元数据表 / 建表 / 视图路由）
原来只关存储、**不释放租约** ⇒ 盘上留一个"未过期但没人持有"的租约，下一次可写挂载被判
`ALREADY_MOUNTED` 直到 TTL 到期（"失败一次把卷锁住几分钟"）。现在统一走 `led_open_fail()`
（释放租约 + 注销 txn→volume 登记 + 关存储 + 回 CLOSED）。

**取证**（`test/test_main.c::test_degrade_*_readonly`，两条都是真造场景）：
① 旧格式卷（两份总账 `format_minor` 打回 LEGACY 并重算 CRC）**可写首开照样挂上**、
`vol_attrs` 报只读、`degrade_reason == 1`、根目录可枚举、`dir_create` 回 `READ_ONLY`；
② 建表路径失败（宿主通道回 `NOT_SUPPORTED`）⇒ **只读挂上**、`degrade_reason == 2`、
`tables_present == 0`，随后同卷**可再次可写首开并真建表**（证明失败那次没留残留租约）。
**负对照**（把这两条新语义临时关掉再跑）：上面 5 条断言全红，`②` 的返回码正是现场那个
`-4` —— 即这条判据确实抓得住今天的回归。

---

### R-19 读路径的映射校验：按本次读的**范围**（含一处**有意的检测范围收窄**）

`stfs_meta_file_read` 每次调用都会校验文件的块映射。批 1-① 之前它**无条件校验整条链**
（`stfs_st_read_clusters(..., VERIFY_CRC32C)` 把每个块真读一遍），代价 ∝ **文件大小**，与请求长度无关：

| 读长度（64 MiB 文件） | 改前 | 改后（默认 range） |
|---|---|---|
| 4 KiB | 548 次 / 67,617,280 B | **29 次 / 143,872 B** |
| 1 字节 | 546 次 / 67,609,088 B | **27 次 / 135,680 B** |
| 64 KiB | 578 次 / 67,740,160 B | **59 次 / 303,616 B** |
| 64 MiB | 94,917 次 / 911,786,496 B | 91,284 次 / 439,271,936 B |

规则：`file_map_range_of()` 把 `[off, off+len)` 折算成块范围，再套**最小比例**
`STFS_META_MAP_MIN_BLOCKS_DEFAULT = 8` 块（读 1 字节也至少覆盖 8 块 ⇒ **简化 ≠ 删掉校验**）；
增益为 `FILE_MAP_RANGE_K_NUM / FILE_MAP_RANGE_K_DEN`（默认 1.0）。整图入口 `file_map_validate()` **逐字保留**。

**三条必须记住的口径**：

1. 读路径做**范围校验**：只校验本次读涉及的块；范围内的块仍逐簇验 CRC、查分配位、验块头。
2. **这是一处有意的检测范围收窄**：远处块的 CRC 损坏不再被「读这个文件」顺带发现。
   负对照（同卷同文件）：改文件中段某数据块 1 B 后读偏移 0 的 4 KiB ⇒ 改前 `CORRUPT`、改后 `OK`；
   改首块块头 1 B ⇒ 两者都 `CORRUPT`；读到被改的那块 ⇒ 改后也 `CORRUPT`。
3. `full` 模式（`ctx.map_validate_scope = STFS_META_MAP_SCOPE_FULL`，工具 `--map-scope full`）
   **恢复整链校验**，使用场景：挂载后自检、`verify` 工具、将来的 scrub / 修复扫描。

开关默认 `STFS_META_MAP_SCOPE_RANGE(0)`；字段是 `stfs_meta_context_t` 的**尾部加性字段**，
老调用方清零即得默认（= range）。
### R-20 目录名内存索引：只改内存查找路径，盘上格式一字不改（2026-12-03，**默认开**）

**问题（改前读数）**：名字查找是**线性扫目录链**。305 个条目 = 77 块（每块 4 个属性槽 ⇒
链长 ≈ 条目数/4），一次创建要付 4 趟整链（查重 / 落点 / 校验）≈ **298 次设备读**；
判据③d「规模不塌方」因此必然不满足（读数见 `PERF-READ-AMPLIFICATION-2026-12-02.md` §19/§26）。

**方案**：每目录一份内存表，行 = {`name_hash`, `主体 a`, `块下标`, `块内偏移`}。
表由**一次完整走链**建成（O(链长)，每挂载一次）；命中后只读那**一块**并就地校验；
表里没有的名字**直接答 NOT_FOUND（0 次块读）**。不改任何盘上字节。

**三条不变量（缺一条就是静默错误）**：
1. 表 = 该目录**全部活条目**的完整快照 ⇒ 只有「表里没有」才允许直接答「没有」；
2. 每个改变目录内容的地方**在提交成功之后**维护/失效（提交失败 ⇒ 盘上没变 ⇒ 表仍然正确）；
3. 命中后交叉校验（name_hash + 主体 a + 折叠全名 + 块内偏移）不符 ⇒ 记 `dir_idx_mismatch`、
   作废该目录索引、退回全链扫描。**绝不把索引的结论当答案**（设计 §4.1）。

**为什么建条目走「维护」而不是「作废」**：`create` / `file create` 在提交成功后把新条目那一行
追加进表（名字哈希、主体 a、块下标、块内偏移都已知 ⇒ 等价于「重建后必然得到的那一行」）；
装不下（容量满 / 偏移超出 u16）就**作废**，绝不追加半个表。这条是读数能不能成立的关键：
若一律作废，每次创建都要重走整链建表，实测只快 1.9 倍（5.75 块/次创建）；改成维护后 2.00。

**失效点**（一律在提交成功之后；`STFS_DIR_IDX_MUT_*` 是仅测试构建的变异开关）：

| 提交点 | 处置 | 变异宏 | 变异后实测 |
| :--- | :--- | :--- | :--- |
| `stfs_meta_dir_create` | 维护（追加一行） | `MUT_CREATE` | 31 项红（含「建完立刻查不到」） |
| `file.c` 文件创建 | 维护（追加一行） | `MUT_FILE_CREATE` | 197 项红 |
| `stfs_meta_dir_link` | 失效目标目录 | `MUT_LINK` | 3 项红 |
| `stfs_meta_dir_rename` | 失效**源 + 目标** | `MUT_RENAME` | 2 项红（新名查不到） |
| `stfs_meta_dir_remove` / `remove_subject` | 失效父目录（同一实现） | `MUT_REMOVE` | 3 项红（含「不得有过期命中」） |
| `stfs_meta_dir_undelete` | 失效父目录 | `MUT_UNDELETE` | 7 项红 |

**三个故意不钩的点**（各有判据，设计 §9.2「变不红的点就是多余的点」）：
· `stfs_meta_dir_close`：只释放句柄槽、一个字节都不写盘；
· `stfs_meta_dir_ensure_room`：只追加**空块**、条目集合不变（留着它反而每次扩块就把刚建的
  索引作废，把省下的整链重建又赔回去）；
· `stfs_meta_dir_set_program_folder`：只改 PROG 位与属性槽，而命中路径到同一偏移**重新解码
  条目** ⇒ 返回的永远是块里的当前值。

**开关与容量（C2/C3）**：`STFS_DIR_IDX_DEFAULT`（`meta_internal.h` 一处）决定默认档；
`stfs_meta_dir_index_set(0)` ⇒ 不建表、不查表，行为逐字等于引入前（hits/builds 恒 0）；
`stfs_meta_dir_index_set_capacity(rows)` 是测试/容量实验口：0 ⇒ 一律不建，1 ⇒ 装不下就不建
（**绝不部分索引**）。表是定长静态内存（task-8 Phase2 起 4 目录 × 4096 行 × 16 B = 256 KiB，**零分配**），
槽超限轮转丢弃；单目录装不下（>4096 行）仍按 C2 整表不建。

**读数**（`dir_chunk_loads` 计数；`stfs_use` 离线，128 MiB 镜像）：

| 场景 | 关（C3） | 开 |
| :--- | :--- | :--- |
| 同一挂载内连建文件，预热到 **305 条目**（链长 77） | **91.00 块/次创建** | **2.00 块/次创建** |
| 同一挂载内连建文件（24 条目） | 10.75 块/次创建 | 2.00 块/次创建 |
| 300 条目单次 `putpat`（一条命令一个进程，冷启动） | 153 块 / reads=1561 | 153 块 / reads=1561（**本条线不变**；属性线打开后 → 78 块 / 1486 读，见 §R-21） |


**为什么「冷启动单次创建」那条不变**：首次建表本身要走一遍整链（75 块），正好等于原本那次
全链扫描的价钱；而创建路径里剩下的目录查找是 `(主体, 属性槽)` 那条
（`find_chunk_loaded`，按主体定位条目所在块）——本条索引**不覆盖它**。
收益要在一个挂载内**反复**创建/查找时才出现，而那正是驱动的工作形态（一次挂载服务成百上千次
创建），表也在那时被摊销掉：305 条目下 91 → 2 块/次创建。

**一条被现有判据当场抓住的缺陷（记下来）**：第一版建表用的是 `dir_chunk_load`，而它对
「对象不存在」的处理是「现场初始化一块空目录」（那是**建目录**路径需要的语义）⇒ 越界的链指针
被当成「末块」⇒ 表建成功、命中块 0 就直接返回 OK，把坏链**藏了起来**。默认打开后
`test_capacity.c:1063`「链指针越界 ⇒ CORRUPT」当场变红（`-6` 变成 `0`）。修法：建表改用
`dir_chunk_read_present`（缺失就是缺失，不初始化），并要求 next 严格递增、块数不超过卷的簇数
——与 `dir_chain_manifest_walk` 同一套判据；任何不符就**不建表**，把判定权交回全链扫描。
修完 126 项容量自测 / 0 失败。这条正是「省重复可以、省判据不行」的又一例（PERF 报告 §17）。

**怎么自测**（两条都必须能红，红不了就等于没测）：

两条都能直接复制执行（在**仓库根**跑；需要一个 zig 与 `fs-api-design` 子模块，与 build.py 同要求）。
变体构建入口是 `40-元数据引擎/test/build_variant.py`：与 `build.py` 共用同一份 SPEC（源清单/
include/链接闭包都从那里取），所以**不会**出现"文档里的源列表过期"这种坑。

~~~bash
# 0) 先看有哪些变体
python "40-元数据引擎/test/build_variant.py" list

# 1) 影子对照：默认开 + 每次索引结论后再全链扫一遍逐条对拍
#    判据：测试全绿（退出码 0），且用例里的 dir_idx_shadow_bad == 0
python "40-元数据引擎/test/build_variant.py" shadow --run

# 2) 变异负对照：6 条，**每一条都期望红**（退出码非 0 才是"被抓住"）
python "40-元数据引擎/test/build_variant.py" mut REMOVE --run    # 期望非 0
python "40-元数据引擎/test/build_variant.py" mut CREATE --run
python "40-元数据引擎/test/build_variant.py" mut FILE_CREATE --run
python "40-元数据引擎/test/build_variant.py" mut LINK --run
python "40-元数据引擎/test/build_variant.py" mut RENAME --run
python "40-元数据引擎/test/build_variant.py" mut UNDELETE --run

# 判读：变体进程**返回 0 = 该失效点没有用例覆盖**（等于没测）⇒ 必须补用例，不是"通过"。
~~~

**边界（不做的事）**：不持久化（每次挂载重建一次 O(链长)，这是"每次挂载"的成本，不是每次操作）；
不索引 (主体, 属性槽) 那条查找（`stfs_meta_dir_find_chunk_loaded` 仍走链）；每目录 4096 行上限
（task-8 Phase2 由 512 抬高：1000/2486 条大目录不再 skipped 退回全链扫描，见
`docs/DIR-PERF-PHASE2-2026-12-31.md`）；4 个目录槽轮转；**不做**部分索引；**不动**块密度（那是格式变更，另立项）。


### task-11 预测机 L2a/L2b（2026-12-31）

在 L1 之上加应用工作负载层（**默认开**：flags 默认 0x1FF = L1+L2a+L2b；回退降 L1-only 0x07F）：

- **L2a**（`8be893f`）：per-image 8 槽 LRU 一/二阶 Markov + 8 文件角色证据（append-log/full-rewrite/cache-temp/asset/config 自动判据）+ 2×2048B `app_head` 对象头预热（只读、标签校验、错误全吞、浪费≤2×2048）；角色只给 L1 hint（抑制 stage 预取等）。`predapp`：角色全判出、两遍设备读 11→8、AppPredHit +14。
- **L2b**：32 项内容捷径表 `content[32]`（ZERO/ALIAS，版本键 epoch/txn；写提交后入表；读在 BLOCK 映射校验之后短路数据簇读）；ALIAS 只复用仍可验证 hash 的源 dbuf 页（不存页副本），源缓存不在即落设备读。`predcontent`：ZERO/ALIAS 命中与字节一致、非零覆盖/额外提交/源关闭后失效回落。
- 观测：stats 28..43 + 全局 `stfs_meta_dbg_app_*/role_*/zero_*/alias_*`；**驱动未接线、未碰 ktbl**。
- 数字：40 全量 **11987/0**、compress **267/0**、file.c 栈帧通过、05 六阶段通过、A0 **203/0**；opaque **3031096**（pred 212688≤224KiB）。
- 文档：`docs/TASK11-L2a-2026-12-31.md`、`docs/TASK11-L2b-2026-12-31.md`。

### task-10 预测机 P1–P9（2026-12-31）

设计稿 `docs/PREDICTION-DESIGN-2026-12-30.md`；落地记录/量测见 `docs/TASK10-PRED-2026-12-31.md`。
按 P1–P9 独立 commit：P1 骨架/默认开关（`STFS_PRED_ENABLE`）→ P2 流与 detector → P3 hashed perceptron/2-bit PHT/令牌桶/throttle/epoch → P4
**复用 task-9 R1 的 64 槽 map-shard LRU**（不建 `pred.map`）→ P5 目录块缓存 4×4088B + path-target 128 条（opaque→**3002144**）→ P6
next-window staging 2×64KiB 预取/命中/写失效 → P7 写侧 locality/window hint + 写后 subject 失效 → P8 ABI v1.36.0
（`stfs_io_hint_t`/尾追加 hint 与 `image_hash`、旧 56/64B 下限；driver 23 个独立 diag 键，不碰 ktbl）+ 05 struct_size 校验 →
P9 默认开（`STFS_PRED_ENABLE=1`，保留 `-DSTFS_PRED_ENABLE=0` 与 `stfs_meta_pred_set(0)` 回退）+ host A/B。

**P9 正确性修复**：`stfs_meta_object_write_prepared()` 低层直写绕过提交（失败注入/恢复直接改盘上对象）时推进 pred epoch，使目录块/path-target/stage 标签失效
（否则 `h02A` 失败后还原对象再删仍命中旧损坏目录块返回 CORRUPT）。全量 **11832/0**（默认开）、compress **267/0**、栈帧自检通过；
05 六阶段通过、A0 **203/0**；diag selftest **113/0**、registry names=2075/slots=4096。host A/B 见 `docs/TASK10-PRED-2026-12-31.md` §6。
### task-9 F1 审计：第 9+ 槽读元数据 LRU（2026-12-31）

`file_rd_cache_get` 原只覆盖 `idx < STFS_META_SLOT_MAX (8)`（驱动槽池 1024 ⇒ 第 9+ 句柄每读都重走
attr/filehead/map validate）。本刀把缓存拆成 `file_rd_meta_t`（6024 B）与 256K dbuf：槽 0..7
保持完整 dbuf+自适预读；槽 8 起按 `(slot,generation)` 进 ctx 新增的 **16 条元数据 LRU**（无 dbuf，
数据仍按需读盘），命中同样跳过 attr/filehead/map validate/reader init/seek。ctx 新增 96,648 B，
opaque `2721760 → 2818408`（05/驱动按 sizeof 自动跟随；磁盘格式不变）。

回归 `test_f1_slot_cache_expand`（selector `f1slot`）：16 并发句柄（槽 0..15）预热后第二遍 16 槽
全部命中（含单独钉槽 15），负对照（临时把 idx>=8 返回 NULL）红 2 处；40 全量 11399/0。
审计/量测/残余登记：`docs/TASK9-CACHE-AUDIT-2026-12-31.md`。

### task-8 Phase2b：主体表 (kind,a,b)→row 哈希索引（2026-12-31）

**问题**：`stfs_meta_subject_index`（subject.c）与 `edit_find_subject`（cow.c）原来都对
`subject_table.head.count` 全表线性扫；create 路径反复调用它们，2486 条目录上 create 约
40,556,926 步线性比较，create 从 400 条的 0.14 ms/个 涨到 0.35 ms/个（Phase2a 后残余）。

**方案**：每卷 ctx 尾部定长静态哈希索引（`stfs_meta_subj_idx_t`，8192 桶 + 8192 行链，
零分配，65,592 B，opaque 2721760）：键 `kind/a/b`（64 位 a/b 吃满，不含 gen；DEAD 行也入表，
重复键取最小 row，与线性扫逐字一致）；懒构建、挂载/重载/回滚/批丢弃 invalidate，
`edit_apply_subjects` 新增/复用行时 `note_add/note_remove` 增量维护（复用 DEAD 行先摘旧键）；
同时把预检 DEAD 复用从"每个新主体扫一遍全表"改成预检扫一次收进 `dead_pool`。
>8192 行/entries 缺失退回线性扫（仍正确）；退回的线性步数在内测 `subj_idx.linear_steps`
可观测（目标 0）。`dir.c` 删除路径三处精确行查找也改走该索引。

**读数**（同机微基准，临时 harness 不进提交）：N=20/100/400/1000/2486 create
0.100/0.090/0.110/0.110/0.141 ms/个（改前 0.100/0.160/0.140/0.251/0.348），open 0.02–0.05 ms/op
平坦；create 阶段 `linear_steps=0`、`fallback_lookups=0`。设计/失效矩阵/测试见
`docs/SUBJ-INDEX-PHASE2B-2026-12-31.md`。

### R-21 (主体, 属性槽) 索引：`file_attr_load` 那条查找（stat 的读数**不是**它 — 实测更正）

**问题（改前读数）**：`file_attr_load`（属性读写 / `truncate` / 关闭时收纳所走的路）用
`stfs_meta_dir_find_chunk_loaded` 按 (主体 a, 属性槽) 逐块扫整条链；300 条目（75 块）时，
一次 `truncate` 要为此多付 **37~75 块**装载（条目越靠链尾越贵）。

**方案**：**同一份表**服务两条查找 —— 一行本来就代表「一个活条目」，同时记着
名字哈希（名字查找的键）与 (主体 a, 属性槽)（属性查找的键）。属性查找在 ≤4096 行里扫内存，
命中后只读那**一块**；表完整且没有这一对 ⇒ 直接 NOT_FOUND（**0 次块读**）。

**独立开关**：`STFS_DIR_SUBJ_IDX_DEFAULT`（`meta_internal.h` 一处，与名字线分开拨）。
两条线的收益/风险不对等（名字线覆盖创建/查找，属性线覆盖 stat/属性读写），读数必须分开量。
**关掉一条只能整表作废**：表是两条线共用的，只关一条会出现「一条用着过期表、另一条不用」
这种分不清的状态 —— `stfs_meta_dir_subj_index_set(0)` 就是这么做的。

**一条被计数推翻的推测（记下来，免得下一个人重复）**：我原来以为 `stat /x150.bin` 剩下的
114 块装载「大头就是 `find_chunk_loaded`」。加上 `dir-idx` 观测行后实测：

~~~
dir-idx: builds=1 hits=1 misses=0 mismatch=0 | subj hits=0 misses=0 mismatch=0 | shadow bad=0/0
~~~

⇒ **stat 根本不走这条查找**（subj 计数全是 0）。真正用它的是 `file_attr_load`：
`truncate` / 属性读写 / 关闭收纳各 1 次。所以本条的收益出现在**写属性/改大小**那一侧，
不在 `stat` 上。这是同一类错误的第四次（前三次都在 PERF 报告里：把两笔成本加在一起算）。

**读数（A/B 同一条命令、同镜像副本；各跑 3 次，逐次相同）**：

| 操作（300 条目镜像） | 关（`STFS_DIR_SUBJ_IDX_DEFAULT=0`） | 开 | 变化 |
| :--- | :--- | :--- | :--- |
| `truncate /x150.bin`（中段） | reads=1616 · blocks=**153** | reads=1504 · blocks=**116** | −112 读（−6.9%）· −37 块 |
| `truncate /x299.bin`（**末块，最坏**） | reads=1727 · blocks=**227** | reads=1578 · blocks=**153** | −149 读（−8.6%）· −74 块 |
| `putpat /p2.bin`（建一个 4 KiB 文件） | reads=1561 · blocks=**153** | reads=1486 · blocks=**78** | −75 读（−4.8%）· −75 块 |

注：`putpat` 这一行同时把 R-20 表里「冷启动单次创建不变」那条**更新**了 —— 属性线打开后
建一个文件的块装载 153 → 78（省掉的正是 `file_attr_load` 那一趟整链扫描）。

**失效点**：与名字线**同一批钩子**（create / 文件创建走维护；link / rename / remove /
undelete 失效）。因为两条线共用一张表，「维护/失效」只有一处可写错，这一点比两条线各自
一套更安全。

**变异负对照（6 条全红，其中 5 条直接打在子线用例 `dir-subj` 上）**：

| 变异 | 结果 | 子线上的红点 |
| :--- | :--- | :--- |
| `MUT_CREATE` | 33 项红 | `dir-subj⑧`（建完目录按 (主体,槽) 查不到） |
| `MUT_FILE_CREATE` | 进程崩溃 | 名字/属性都查不到后测试壳子拿无效句柄继续跑（测试侧连带） |
| `MUT_LINK` | 5 项红 | `dir-subj⑦`（新属性槽查不到） |
| `MUT_RENAME` | 4 项红 | `dir-subj⑥` |
| `MUT_REMOVE` | 4 项红 | `dir-subj④`（「不得有过期命中」mismatch 0→1） |
| `MUT_UNDELETE` | 8 项红 | `dir-subj⑤` |

**边界**：只覆盖**精确** (主体 a, 属性槽)；「按主体模糊找」（`remove_subject` 的全库扫描）
不覆盖，仍是链扫描。影子对照同样覆盖两条线（同一份表、同一套交叉校验）。


### R-22 读数纪律：计数必须与判据**一一对应**（今天用四次错误换来的）

事故形状都一样：**一个总数 + 一句"大头是 X"的推测**。

| # | 当时的推测 | 实测推翻它的那个数 | 出处 |
| :-- | :--- | :--- | :--- |
| 1 | 「`stat /nope` = 只挂载」 | `mountonly` = 17 读，而 `stat /nope` = 11,721 | PERF §9.3 |
| 2 | 「kind5 ≈ 行数 ⇒ 每次写按行加载」 | `alloc info`：那 310 次是 **RW 挂载**的 | PERF §19.4 |
| 3 | 「`stat` 剩下的 114 块大头是 `find_chunk_loaded`」 | `dir-idx` 行：`subj hits=0 misses=0` | PERF §30.2 |
| 4 | 「剩下的 38 块是名字查找的扫描」 | `dir-site` 行：`ENUM=38`，`NAME_SCAN=0` | 本节 |

于是定下三条（写进代码，不靠记性）：

1. **一个计数器只服务一条判据**：名字线与属性线的 hits/misses/mismatch **分开记**
   （`dir_idx_*` 与 `dir_subj_*`）。混成一个 `hits`，就会继续以为 stat 变快了。
2. **块装载按调用点分桶**（`dir_chunk_loads_by_site` + `STFS_META_DIR_LOAD_SITE_LIST`）：
   想知道"剩下的块是谁干的"，让每个调用点自己报数。桶名与下标顺序只有**一条 X 宏**，
   `dir.c` 与 `tools/stfs_use.c` 都从它取 ⇒ 两边不可能漂移。
3. **工具出口把账分开打**：`io-count` / `dir-walk` / `dir-idx` / `dir-site` 四行，
   分别对应"设备读写 / 走链次数 / 索引命中 / 块装载归属"。读数时**先看分桶再归因**。

**分桶读数（300 条目镜像，各命令一次；`dir-site` 行原样）**：

| 命令 | 块装载总数 | 分桶 | 读到的结论 |
| :--- | :--- | :--- | :--- |
| `stat /x150.bin`（中段） | 114 | `BUILD=75 NAME_HIT=1 ENUM=38` | 剩下的 38 块是**枚举**，不是查找 |
| `stat /nope.bin`（未命中） | 75 | `ENUM=75` | 未命中 = 把整条链枚举一遍 |
| `ls /` | 75 | `ENUM=75` | 列举本来就是每页一块 |
| `putpat /p3.bin`（建 4 KiB） | 78 | `BUILD=75 SUBJ_HIT=1 ENSURE_ROOM=1 LOAD_EX=1` | 创建路径**没有**枚举 |
| `truncate /x150.bin` | 116 | `BUILD=75 NAME_HIT=2 SUBJ_HIT=1 ENUM=38` | 同上：枚举来自消费者按名解析 |

**这条分桶带来的结构性事实（下一轮的前提，先不动手）**：
`stat` / `ls` / 以及消费者"按名字打开"走的都是 **`stfs_meta_dir_enum` 逐页枚举**，
而不是内部的 `stfs_meta_dir_find_entry`（包内公开面里**没有**"按名直接找"这个入口，
调用方只能枚举 + 比名字）。所以：

· 名字索引救不了 `stat` / `ls`：那条路的成本是**页数**（链长），不是查找方式；
· 名字索引只对**包内**用 `find_entry` 的路径有效（create / link / rename / undelete 的查重）；
· 要让消费者的按名解析变快，只有两条路：给公开面加"按名直查"入口（**API 变更，冻结中**），
  或让调用方改用别的契约。两条都不在 40 包内可决定 ⇒ **先报数，等裁定**。


### R-23 枚举每页只读**一次**（合并探测与装载；读次数减半，页数/行为不变）

§R-22 的分桶暴露了一笔纯浪费：默认枚举路径每取一页把**同一块读了两遍**——

1. 先用 `stfs_meta_subject_read` 探测这一块存不存在（块已经读进 `buf`）；
2. 再 `dir_chunk_load` 把同一块**又读一遍**（只为拿头/视图）。

当初分两步是因为 `dir_chunk_load` 对对象不存在会就地初始化成空块（建目录需要的语义），
枚举不能用它判链尾。但**探到存在之后**再读第二遍是纯冗余：为建表加的
`dir_chunk_read_present`（读一次 + 校验头 + 用 present 区分缺失）恰好就是合并版。

**读数（300 条目镜像；四条命令各跑 3 次，逐次相同）**：

| 命令 | 改前 | 改后 | 变化 |
| :--- | ---: | ---: | :--- |
| `ls /` | 167 读 · 75 块 | **92 读** · 75 块 | **−45% 读**，页数不变 |
| `stat /x150.bin` | 170 读 · 114 块 | **132 读** · 114 块 | −22% 读；分桶不变（BUILD 75 + NAME_HIT 1 + ENUM 38） |
| `stat /nope.bin` | 167 读 · 75 块 | **92 读** · 75 块 | −45% 读 |
| `putpat`（**对照：不走枚举**） | 1486 读 · 78 块 | 1486 读 · 78 块 | **不变**（证明没碰别的路） |

**判据强度不变**：容量批次 **126 项 / 0 失败**；其中「链指针越界 ⇒ CORRUPT」「链指针回环 ⇒
CORRUPT」两条走的是 `find_entry → dir_chain_manifest_walk`（那趟**校验**本次一字未动），
所以它们仍然以期望的 `-6` 通过——不是被改成绿的。

**分桶标签也修了**：`dir_chunk_read_present` 现在收 `site` 参数，枚举记 `ENUM`、建表记 `BUILD`。
（第一版忘了传，`dir-site` 把枚举的 75 页记成了 BUILD=75 —— 观测面自己撒谎，当场发现并修。）

影子对照 **3634 项 / 0 失败**（两条索引线都在）、6 条变异负对照仍全红。

### R-24 提交点**后置屏障**（开关 `commit_flush`，默认关）：让"提交了"自己证明 durable

**原来哪里不对**（2026-12-14 耐久性审计 §五十三 ①）：`stfs_meta_ledger_commit()` 连 `sync` 形参都没有、
函数体无 flush；唯一的"提交后持久化"能力在 `txn.c` 的 `sync != 0` 分支，而生产调用点 **15 处全传 0u**
（`file.c` 6 + `dir.c` 9）⇒ 最后一批提交的 durable 靠"**下一个事务的屏障**"兜底。写完立刻断电：
提交扇区整块丢 = 回上一版（良性）；**撕裂写** = 主副本 CRC 不过、回退副副本并返回
`LEDGER_PRIMARY_CORRUPT`，而驱动挂载 flags 不含降级同意位 ⇒ **整卷挂不上**。

**改法**：主副本 v1（提交点）写成功之后、**副副本之前**，再下发一次
`stfs_st_flush(ctx->storage_handle, 1u, &barr)`（`sync = 1`，契约见 `storage.h` §9）。
位置在 `ledger.c` 的"提交已生效"段之后——C2（R-16）保证的是"先数据、后提交点"的**顺序**，
不保证提交点**自己**到了介质；两者是两笔账，互不替代。

* **开关**：`ctx->commit_flush`（尾部加性字段，调用方填；**每次提交现读、不缓存**）。
  `0` = 关（默认）⇒ 与引入前**逐字相同**（`if` 是唯一入口，语句/设备调用/计数一个都不发生）；
  `1` = 开。为什么是开关：一次提交多一次设备屏障（SSD 约 0.1–1 ms），代价要能 A/B 归因
  （与 `io_batch_bytes` / `cooling_gate` 同一条纪律：调用方填策略、本层不改默认）。
* **次数**：每次提交 **+1**（与 C2 一样是"提交一次、屏障一次"，不随对象数增长；批量 N 条仍只付 1 次）。
* **失败语义（关键）**：屏障失败**不改提交结论** —— 提交点已落盘、内存视图已切新版本，
  事实是"已提交"。若把失败当错误码上抛，`txn.c` 会按"确定未生效"记 ABORTED 并让调用方重试
  ⇒ **双提交**。故**仍返回 `STFS_OK`**，把"持久性未证"落成三样可观测事实：
  `ctx->durable_unproven`（粘性标记，`volume_open` 清零）、`stats.commit_flush_fail_n`、
  `stats.commit_flush_last_error`（**原始错误码**，上层据此判是哪一类失败）。
  设备无屏障原语（`device_barrier == 0`）同样置标记，但记在 `stats.commit_flush_no_barrier_n`：
  "屏障失败"与"没有屏障"是两种现场，混成一个数就分不清该修哪。
* **不改变盘上格式**：不加字段、不改判据、不改任何既有错误码语义。
* **同名不同义（2026-12-16 裁定；三个一起记，别只看名字）**：耐久性有三个开关**名字像、方向不同**，
  混一个就会"以为在加耐久性，其实在减屏障"：

  | 开关 | 层 | 位置 | 加/减屏障 | 管什么 |
  |---|---|---|---|---|
  | `ctx->commit_flush`（驱动侧 `Parameters\CommitFlush`） | **40** 元数据 | `meta.h`（本 R-24） | **加**：每次提交 +1 | 提交点（总账主副本）自己落盘 |
  | `STFS_JOURNAL_OPEN_CALLER_BARRIER` | 50 日志 | `journal.h`（`1u << 4`） | **减**：2 次 ⇒ 1 次 | 日志提交点那次由 C2 覆盖 —— **方向相反** |
  | `STFS_SP_DURABILITY` | 20 用户态安全路径 | `safepath_platform_user.c` | **加**：每笔写穿 / 每批一次 flush | `tools` 路径（`stfs_use` / `d0_mkfs`）的 `WriteFile` 是否落介质 |

  怎么区分：看**读的是谁的计数** —— 40 看 `stats.commit_flush_n`、50 看 `stats.journal.commit_barriers`、
  20 看它自己的提交入口计数。三者**不互相代证**；把 50 那个当"耐久性开关"打开，屏障数是**降**的。

**取证**（`test/test_main.c::test_commit_durable_flush`，屏障回调 + 设备写轨迹当探针）：
① 开关=0 ⇒ 一次提交仍**恰 1 次**屏障、`commit_flush_n == 0`、无标记；
② 开关=1 ⇒ **恰 2 次**，且第 2 次发生时轨迹里**已有**主总账 v1 扇区（LBA 65536）⇒ 顺序；
③ 屏障失败（关 C2 让本次提交只剩后置那一次，一次性注入）⇒ 返回 **`STFS_OK`**、`committed = 1`、
载荷可见、事务终局 **COMMITTED**、标记=1、`fail_n`=1、`last_error`=原错误码，
**同一事务再提交零设备写**（幂等）⇒ "不会双提交"的判据；
④ 无屏障原语 ⇒ `no_barrier_n`=1 且置标记；⑤ 同一挂载内关回去 ⇒ 立刻回到 0 次（开关不粘）。

**读数仪器（2026-12-16）**：`test/test_main.c::test_durability_default_readout` 把「开关两臂」
放在**同一形状**上量一次，好让「翻默认」这件事有一张能核对的表（批内 5 笔）：

| 形状 | `commit_flush` | Δ提交点 | Δ后置屏障 `commit_flush_n` | Δ设备屏障 |
|---|---|---:|---:|---:|
| 批内 5 笔 | 0（今天的默认） | +1 | 0 | +1（只剩 C2） |
| 批内 5 笔 | 1 | +1 | +1 | +2（C2 + 后置） |
| 不包批 5 笔 | 1 | +5 | +5 | +10 |
| 回退臂（批内 5 笔） | 0 | +1 | 0 | +1（与第一行逐字同数） |

⇒ 批把屏障从 **10 降到 2**（5×）；而「默认开」缺的**不是**这个值，是「驱动怎么把 0/1 递进来」
——见 `docs/DURABILITY-DEFAULT-ON-2026-12-16.md`（含通道的三条死路与拍板项）。

**通道（2026-12-16 第二笔，已接）**：`Parameters\CommitFlush`（默认 **0 = 关**）⇒ 驱动填
`mm.commit_flush` ⇒ 05 按**存在性**（`STFS_VOLUME_META_MEM_HAS`）搬进本层的 `ctx->commit_flush`。
契约侧 = `stfs_volume_meta_mem_t` 尾追加该字段（56 → 64 B，v1.31.2 PATCH，**不抬 MINOR**：该结构自带
加性承诺、05 的闸门是加性闸门 ⇒ 旧宿主照挂、行为逐字不变）。驱动两个诊断键：`CmtFlushOn`（策略值）、
`OvOptsCmtFlush`（交给 `volume_open` 的那一份）。**默认仍是关**——在「批」没有产品消费者之前打开，
只是把每次提交的屏障翻倍（见下表 10 次 vs 2 次的同一笔账）。

**接线缺口（如实登记，未做）**：本轮文件范围不含 `windows-driver/`，所以
`Parameters\CommitFlush` **尚未被驱动读取** ⇒ 生产上开关仍是 0（旧行为）。库侧机制与判据已就绪，
接线只需驱动在 `volume_open` 之前填 `d->mctx.commit_flush`（与 `IoBatch` 同一读法、
`StfsWinReadParamDword(&g_stfs_reg_path, L"CommitFlush", 0u)`，并补一个 `CommitFlushOn` diag 键）。
在那之前，"写完立刻断电丢最后一批提交"这个缺陷**仍在**——本改动只是把"修它"变成一次开关。

### R-25 task-94 结案：失败写尝试「528,384 B 泄漏」= 回收站保留（预期预留，不是泄漏）

**现象**（wr171 vs wr169/wr172，V17 负载：copy 4 MB 成功、8 MB 与 32 MB 各报「磁盘空间不足 / 已复制 0 个文件」）：
`SPACE-final` 可用 5,619,712 vs 5,091,328，差 **528,384 B = 129 簇 × 4096**；最终目录清单完全相同。

**根因（不是失败路径漏释放）**：
1. 写路径自己的失败回收是完整的：`file_chain_write_impl` / `file_append_fast_impl` 的每个失败出口
   都经 `file_chain_release_segs()` 归还本函数申请过的簇（`file.c:2293-2385` 契约「失败时本函数负责
   全部归还」；`file.c:7575` / `:7076-7089` / `:7115-7124` / `:7279-7307`）。
2. 真正留下分配记账的是 **copy 失败后目标文件被删除**，而 40 的 **B4-② 回收站语义默认开启、宽限 30 天**：
   `dir_remove_entry()` 在 `rec_en && rec_grace && recursive == 0` 时给目录项打 `FLAG_RECYCLE` + 时间戳、
   强制 `mark_only = 1`（`dir.c:2210-2231`）；`mark_only != 0` 不把主体行转 DEAD、不调释放通道
   （`dir.c:2280-2294`，`reclaim_object` 保持 0）⇒ **部分目标文件的整对象簇留在回收站里**。
   默认值：`ctx->recycle.struct_size == 0 ⇒ enabled = 1 / grace = 2592000 s`（`dir.c:2357`、`meta.h:1598`）。
   回收站条目对活查询（`dir_find` / 枚举 / `dir /a`）不可见 ⇒ 目录清单看起来一样。
3. `win11` 驱动 CLEANUP 的删除走 `dir_remove_subject(..., 0u)`（`windows-driver/stfs_win.c:21171`），
   落到同一分支；驱动回收站清扫 `force=0` 只回收已过宽限项（`stfs_win.c:6286`），30 天内不会退空间。

**实测（`stfs_use`，128 MiB 卷 / 4096 B 簇）**：
- 失败写 + `rm`（回收站默认开）：`alloc info` used 20,626 簇 / 回收站 `recycle list` 见该条 / `rm` 后 used 不降；
- `recycle purge`：`clusters_released=18543`，used 回到 2083（基线，+2 簇为目录/元数据尾块）；
- 失败写 + `--recycle off rm` 连做 3 轮：每轮 `alloc info` used 都精确回到 2083（写路径零泄漏）。
- 结论：**同一失败序列重复 N 次不会无限净降**；重复失败只把回收站填到分配器 5% 保留线（`alloc.c:stfs_alloc_reserve_check`），
  之后 copy 立即 NO_SPACE（0 字节写入）；`recycle purge` 或 30 天宽限到期后归还全部簇。
  wr171 与 wr169/172 的 129 簇差额 = 两次失败尝试中「写到一半就被删进回收站」的保留文件大小差
  （copy 在分配器保留线附近分批写入，失败点随碎片/请求几何浮动），不是特殊结构尺寸。

**判据（钉住，不许再当泄漏查）**：`test/test_main.c::test_task94_failed_write_recycle_retention`
①失败追加后 `allocated/freed` 增量相等；②`rm` 后 live 不降、`recycle list` 见该条；③`recycle_sweep(force=1)`
后 `clusters_freed` 增量 ≥ `clusters_released`。变异自证：把 `dir.c:2210` 回收站分支短路 ⇒ ②/③ 必红。

### R-26 总账 v4 提交字段清单：`refcount_table_cluster/clusters` 必须真的进盘（task-207）

**原来哪里不对**（task-190 如实登记的泄漏）：`stfs_meta_ledger_commit()` 的字段清单里没有
v4 的 `refcount_table_cluster` / `refcount_table_clusters`（`stfs_meta_ledger_edit_from_view()` 也漏抄）。
引用计数表的新像每次提交都落盘，总账扩展里那两位却恒为 0：重挂后被当成「该卷没有表」而重建；
`refcount_store.c:459-460` 取 `o->old_cluster = ctx->ledger.refcount_table_cluster`（恒 0）⇒ 阶段 E
看到 `old_cluster == 0` 跳过 ⇒ 每次提交换掉的旧计数表根都不归还（每次泄漏 1 簇）。

**改法**：
- `ledger.c` 的 `stfs_meta_ledger_edit_from_view()` 抄上两位；`stfs_meta_ledger_commit()` 应用时
  非 0 成对写入视图（0/0 = 沿用当前值）。提交侧同口径校验：指针/簇数必须同 0 同非 0、簇数
  ≤ 单对象上限、保留位必须 0，否则 `INVALID_ARG`（零设备写）。读侧 `led_ext_crosscheck` 早已校验。
- 同族 `next_obj_id` 也已补应用（静态差集判据在改前抓到：`edit->next_obj_id` 从未被读，
  `meta.h` 注释却写着「0=沿用 / 非 0 写入」）。
- task-164 ③ 判据从泄漏读数 `<= 3` 改成真值 `== 4`（本次提交换掉的表像 = 子卷表旧像 +
  主体表旧像 + 旧计数表根 + 旧计数表分片），并单独判旧根簇在状态位图里回到空闲；**不是放宽**。
- 新增 `verify/check_ledger_commit_fields.py`（接入 `gate_all`）：把「提交结构字段 × edit_from_view
  × commit 体」「扩展持久字段 × led_build_ext × led_view_from_ext」做成机械差集，带 `--self-test`。
  改前源码上 5 处红；补齐后绿。`mutate.py` 同卡补一条变异（删掉提交应用 ⇒ 新判据必红）。

**读数**：40 套件 4988→5029 项 / 0 失败；③ freed +3→+4、④ +4→+5；新用例读回 8/1→13/1、
重挂仍 13/1 且 `refcount.dirty == 0`（装载而非重建）。`mutate.py -k task-207` 1/1 抓到。
完整证据：`docs/TASK-207-LEDGER-REFCOUNT-COMMIT-2026-12-16.md`。

### 6.x 配额（v1.9.0 能力位 `STFS_CAP_QUOTA`，2026-12-15 W3-7）

- **语义**：`stfs_quota_t` 按**责任主体**计量 —— 本 FS 主体词汇表（`stfs.h:555-572`）里
  可计量的只有 `STFS_SUBJECT_VOLUME`（a=b=0）与 `STFS_SUBJECT_FILE`（a=FileId）；其余 kind
  ⇒ `INVALID_ARG`（契约没有"用户/组/目录子树"主体，缺口已登记在 `quota.c` 头注释）。
- **用量是派生值**（不累加）：`obj_clusters × cluster_size`（`du` 式计费空间，含该文件自己的
  对象：文件头/映射/数据块）。旧路径 CoW 提交（`cow.c:1019/1023`）与释放路径已唯一维护
  `obj_clusters` ⇒ 再累加一份就是第二套实现。`quota_get` 一次内存镜像扫描，零 I/O、零挂载成本。
- **超限语义**：`flags` bit0 = 硬限制 ⇒ 超限即拒 `STFS_ERR_QUOTA_EXCEEDED`(-71)（判定点在
  `file.c` 写入口（新尺寸算出、分配之前）与 `file.c` 建文件 / `dir.c` 建目录的建对象前）；
  bit0 = 0（缺省）= **只记账不拦**（NTFS 缺省口径）。被拒的那次不留痕（闸门在分配之前）。
- **持久性**：上限表**不落盘**（卷上下文定长 32 槽，挂载即空表）；要跨挂载持久需在契约里
  给配额对象/卷属性位置（格式变更，未做）。
- **已知缺口**：契约两处拒绝码不一致（`stfs.h:1698` 写 `NO_SPACE`、设计文档 §21.2 写
  `QUOTA_EXCEEDED`；本实现取 -71）；`quota_set` 的 `used_*` 入参语义未定义（本实现忽略）；
  小文件进 pack 后其数据簇记在 pack 所有者名下 ⇒ 文件级 `used_bytes` 停在"文件头 1 簇"，
  卷级仍准确；`limit_inodes` 只对卷级主体生效。明细见 `quota.c` 头注释。
- **判据**：`test/test_main.c::test_quota_get_set`（空表 ⇒ `limit_*=0` OK；写 4096 B ⇒
  文件 `used_bytes=4096`（1 簇）、卷级 `12288`；软限 4096 下仍能写超并读回 `12288 > 4096`；
  硬限 = 当前用量 ⇒ 再写被拒 `-71` 且用量不变；卷级 `limit_inodes` 硬限挡住建文件/建目录）。
- **产品路径消费者仍为 0**：驱动侧无 `FSCTL_QUERY_QUOTA`/`FSCTL_SET_QUOTA` 分支
  （`windows-driver/` 全目录 0 命中）。

## 七、测试覆盖（`test/`）

| 用例 | 覆盖 | 关键断言 |
| :--- | :--- | :--- |
| `AC-40.1` | 只读挂载读出完整卷信息 | 与**手写总账**（测试侧独立写字节）逐字段比对：ABI/簇大小/`mounted_at_seq`/卷标/UUID/快照与子卷计数/容量/紧急保留/`features_ignored`/跨文件区/根日志区/检查点位置/副总账 LBA；只读挂载**零设备写**；`ledger_verify` 双份自洽；**手写镜像与实现写出的镜像逐字节一致**（格式双向锁定）；建表后只读重挂载仍零写 |
| `AC-40.2` | 四种 `txn_scope` 各自原子 | 四范围各一轮：只暂存后旧版本全可见、提交后新版本全可见（不存在半新半旧）；`crossfile_possible` / `structural` / `allowed_kinds` 可见；`FILE` 范围拒绝 `FOLDER_LOG` 主体（语义差异不抹平） |
| `AC-40.3` | `affected` 恰好覆盖实际变更主体 | 逐主体比对世代号（提交前后快照式比对）：数量、内容、无重复、带上权威世代；未触及主体世代不变 |
| `AC-40.4` | 常规变更不递增 `VOLUME` 世代 | `FILE`/`MULTI_FILE`/`METADATA` 三范围提交后 `VOLUME.gen` 不变；`STRUCTURAL` 才 +1 |
| `AC-40.5` | 未提交修改完全不可见 | 暂存阶段**零设备写**、旧版本仍可读、旧对象盘上字节不变；回滚后仍旧；再提交才变新 |
| `AC-40.6` | 冻结主体拒绝新写入 | `SUBJECT_FROZEN` + **零设备写**；`subject_query` 报 `FROZEN` / `HANDOVER_PENDING`；`gen_map` 可给出 old→next；原内容不被改动 |
| `AC-40.7` | 转换可中断续作 | 预算 1 簇连跑 vs 一次做完：最终世代/内容/映射一致；**跨重挂载**断点存续（`CONVERTING` + 进度 50%）；越半数只给"资格"（`handed_over == 0`、目标世代未变）；完成时目标世代 +1、`handed_over == 1`；无目标身份 → `DEAD` 整体丢弃 |
| `AC-40.8` | 快照创建不复制数据 | `copied_bytes == 0`；空间增量 == 元数据簇数（≤ 3）；快照根指向**原**元数据根；数据对象位置不变；旧根簇未被擦除；快照树父子销毁纪律；`COW` 克隆 0 数据簇 / `FULL` 克隆真拷贝且分配量可核验；子卷归属纪律 |
| `AC-40.9` | 可引导卷强制内核文件豁免 | 卷属性由引导文件表**探测**得出；`allow_kernel_file_move` 被强制为 0 且**如实回报被强制**；只影响该项；非引导卷不强制；实现能力不含 `STFS_CAP_BOOT`（`INV-7`） |
| `AC-40.10` | 总账校验和错误可降级 | 篡改主总账 → `LEDGER_PRIMARY_CORRUPT` 且 `out` 有效、`from_secondary == 1`、卷标取自副总账；**未显式允许降级则拒绝挂载**；指定副本读取两个降级码各自可达；`ledger_repair` 修复后主副本恢复可信；两份皆坏 → `LEDGER_SECONDARY_CORRUPT` |
| `AC-40.11` | 三类失败可区分 | 在**提交点**（主总账 v1 扇区）分别注入 `TIMEOUT` / `CORRUPT` / `INTEGRITY_UNCERTAIN`：返回码、`retryable`、事务状态三者逐条对应；`TIMEOUT` 后可重试成功；`CORRUPT` 后旧版本仍在且可重挂载；`UNCERTAIN` 后重试被拒且**零新设备写**、不可回滚 |
| `AC-40.12` | 日志量超 1% 判定需强制检查点 | 刚好等于上限 → 不强制；上限 +1 字节 → `OVER_LIMIT` + `forced`；上限 = `ceil(分区 × 1%)`；**判定零设备写**（执行在包 50）；计数可观测；30–60 min 间隔线可判 |
| `AC-40.13` | differ 双观测面同口径 | 主副本 v1 完好、只弄坏 EXT 槽（read_copy 返回 -100 但 view.valid=1）+ 副副本 txn 不同 ⇒ stfs_meta_ledger_verify 的 copies_differ 必须为 1（与 ledger_load 同口径）；变异验证：改回旧口径（两份 rc 都 OK）该 AC 立刻红 |
| 附加 | 契约与边界 | `needs_rescan` 契约（损坏位图不阻断挂载、`bitmap_trusted == (needs_rescan == 0)`、重扫归零）；对象头篡改 → `CORRUPT`（含"**簇头 CRC 自洽、对象头 CRC 不符**"的**分层校验**用例）；`BAD_SECTOR_SHARD` 世代号与包 30 一致；只读卷写路径全拒（事务/冻结/快照/子卷/总账）而读正常；空卷表缺失可见 + 事务返回 `RECOVERY_REQUIRED`；保留名与超长名拒绝（含大小写与带扩展名形式） |
| 附加（B9） | 多簇对象写聚合为一次范围调用 | K=2 簇：设备写**恰 K 次**（与聚合前同值，不假装设备 IO 变少）、设备读 **0 次**（整簇快路无读-改-写）、`storage.stats.cluster_writes` 精确 **+K**（只在范围写路径推进 ⇒ 聚合路径的机器证据）；写后整对象读回：簇数一致、**载荷逐字节**一致（K 簇偏移未错位） |

### 测试强度：变异测试（`mutate.py`，自查而非"跑绿即收工"）
对实现注入 **15 处**定向缺陷，逐条确认由**对应的 AC** 抓到（15/15，0 漏）：

| 注入的缺陷 | 应由谁抓到 |
| :--- | :--- |
| 卷信息不取自总账（硬编码 `mounted_at_seq`） | `AC-40.1` |
| 提交只写一半对象（原子性破坏） | `AC-40.2` |
| `affected` 永不与实际变更匹配 | `AC-40.3` |
| 每次提交都递增 `VOLUME` 世代 | `AC-40.4` |
| 冻结主体被静默接受（两处检查同时去掉） | `AC-40.6` |
| 移交完成不递增目标世代、不认领对象 | `AC-40.7` |
| `COW` 克隆也复制数据 | `AC-40.8` |
| 可引导卷不强制内核文件豁免 | `AC-40.9` |
| 主总账降级被藏起来（返回 OK） | `AC-40.10` |
| 不确定的提交被当成可重试 | `AC-40.11` |
| 日志量上限判定用 `>=`（边界错） | `AC-40.12` |
| 忽略 `needs_rescan` 契约（位图恒可信） | 附加·`needs_rescan` |
| 保留名大小写拦截失效（`con.txt` 放行） | 附加·名称纪律 |
| 不校验元数据对象头 CRC32C | 附加·对象头校验 |
| v1 内嵌链闸门失效（旧表示被静默接受；历史实测后果 = 70 重建看不见该链 ⇒ 在用数据块被当空闲发出） | 附加·R1-v1 退役头闸门（`FREEZE.md` §7.1；用例内负对照 `neg⑥v1`） |

> 这轮自查另有**真实缺陷**收获：AC-40.7 的等价性断言抓到转换游标的 off-by-one
> （见 R-10）——分工序与一次性用例各自单跑都是绿的，只有对照着比才暴露。

### 环节1 首次合练（跨包端到端）——**40 只参与，不另建一套**

**权属（重要）**：合练夹具与合练测试是**共享工程设施**，不在本包交付面内：

| 东西 | 位置 | 归属 |
| :--- | :--- | :--- |
| 统一最小卷镜像夹具 | `verify/fixtures/stfs_fixture.{c,h}` | 共享设施 |
| 合练测试与驱动（5 个用例，95 项断言） | `verify/joint/joint_main.c` + `run_joint.py` | 共享设施 |
| 接入聚合验收入口 | `verify/run_all.py` 的 `joint_exercise()` 阶段 | 共享设施 |

本包**不复制**这套夹具、**不另写**一份合练测试（并行开发最忌讳同一件事做两遍）；
本包在合练里的角色是**被钻孔的那一侧**：40 的只读挂载栈是主链路，
夹具写下的镜像由 40 挂载、异常注入经 20 的 L4 与 30 的存储层穿到 40。

**复现**：`python verify/joint/run_joint.py`（或 `python verify/run_all.py` 的合练阶段）。

**40 侧需要遵守的夹具约定**（供夹具/另两包参照）：

| 约定 | 内容 |
| :--- | :--- |
| 镜像必须"成对" | 跨包镜像须**同时**含 v1 前缀与 40 的 v2 扩展（`txn_id`/`cluster_size`/`root_log_cluster` 三项交叉校验相符）；只有 v1 的副本会被 40 判为**该副本不完整**（`ext_valid == 0`，`ALLOW_DOWNGRADE_SECONDARY` 下可挂载但 `tables_present == 0`，**不是**"空表"） |
| 两个扩展槽 | 每个副本的扩展占总账区第 1、2 扇区（双槽），缺一不可——单槽时半写窗口无法自动回滚 |
| 卷几何所有者 | 包 20 `test/test_device.h` 的 `TD_*`（引用常量即可；测试头不在别包 `sources` 里，**不能**进 `link_only`——`check_deps.py` B 段） |

**合练给我带来的两处修正（都已落地）**：

1. **真缺陷（观察项 O-1）**：降级时 `stfs_meta_ledger_view_t::primary_corrupt` 为 0 而
   `stfs_meta_volume_status_t::primary_corrupt` 为 1——两个字段描述同一事实却口径不一致，
   按视图判断的调用方会得出相反结论。已修（`ledger.c`：降级分支同时置位视图字段），
   并在 **AC-40.10 的证据里加了一条断言**钉住它（本包 CI 即可防回归，不依赖合练）。
2. **跨包静默遮蔽（仅观察，本次未改代码）**：20 与 40 的 `test/test_device.h` 曾**共用 include guard
   `STFS_TEST_DEVICE_H`**（30 用的是 `STFS_TEST30_DEVICE_H`）⇒ 同时包含两者时后一个被
   **静默跳过**。本包撤掉合练段后**已不再包含 20 的测试头**，故本次**不做**改名（最小改动）；
   但该撞名对任何同时包含两者的翻译单元仍是陷阱，且 `check_deps.py` 的 **E 段只扫包根 `*.h`**、
   `test/` 不在范围内 ⇒ 这类撞名当前无人抓。**建议由共享设施决定**是否把 E 段扩展到 `test/`
   （或加一条"跨包同名头 + guard 相同 → FAIL"）；本包不改 `verify/`。

---

## 八、边界与不做的事（避免各自解释）

- ❌ **不做分配**：空闲空间与 extent 归包 70；本层只声明"要一段连续簇"的回调，
  分配前先过包 30 的 `INV-8` 闸门（检查在**分配之前**）。
- ❌ **不做卷级布局权威**：簇空间只有 `stfs_st_geometry_default()` 一份推导；
  可配置的数据区起点属格式 v2 议题，不在 40/70 各自发明。
- ❌ **不执行检查点**：日志量核算与判定在本包，执行在包 50。
- ❌ **不实现三层日志的物理布局与恢复重放**：那是包 50；本包只给恢复提供事实链
  （`txn_id` 交叉校验、`copies_differ`、降级码、`needs_rescan`）。
- ❌ **不做跨文件区分发**：`MULTI_FILE` 的"可能进入跨文件区"只作为**语义差异**在接口上
  可见（`crossfile_possible`），实际分发归包 60。
- ❌ **不解释文件夹日志/文件映射的载荷语义**：本层搬对象、管表、换指针；载荷语义属 70/90。
- ❌ **不算引用计数**：旧版本簇在有快照时只登记孤儿，回收归包 70。
- ❌ **不宣称为备份**：快照与卷同命（开发包 40 常见坑 5），README 与接口注释都不这么说。
- **未定义项不发明**（`10-公共约定` §10）：并发模型与锁粒度（v1 单线程无锁）、
  崩溃一致性分级保证、配额/send-recv/SMB 锁语义。
- **格式 v2 议题（记录在案，未实施）**：按卷配置数据区起点；簇号超出 `uint32` 的卷；
  跨文件区与日志量上限的联动。

---

## 九、维护

1. 改公共约束只改 `10-公共约定.md`；改 ABI 只改 `stfs.h`（API 仓库，已冻结）。
2. 本包只负责：磁盘格式 v2 追加的**总账扩展与元数据对象**（`stfs_meta_layout.h`）
   + 实现 + 测试。分区固定偏移与总账 v1 前缀一律引用包 20 的 `stfs_disk_layout.h`，
   簇头与几何一律引用包 30，**不得自建副本**。
3. 新增验收标准沿用 `AC-40.<序>` ID 前缀；完成的项在 meta 仓 `开发包.md` 的
   "实现状态"小节标记 `[x]`（并在证据里点名测试函数），不删除原条目。
4. 改动磁盘布局（扩展记录字段、对象头宽度、表容量/条目宽度）必须同步更新本 README
   §四与包内静态断言——二者不一致即视为格式漂移，`verify_freeze.py` 会拦下。
5. 收尾自查三件事（建议后续包沿用）：① 补齐对照与边界用例；② 跑变异测试确认每条 AC
   真能变红；③ 把隐含契约显式化（例如 §五 的两条约定）并写进 README 供下游引用。

---

## 附录：2026-09-28 本期变更与纪律（统筹记行，与 `COORDINATION.md` §8 对应）

**本期本包从"目录层零实现"推进到"目录层 + 文件层全部落地"**，新增/修改：

| 面 | 文件 | 要点 |
| :--- | :--- | :--- |
| `dir_create`／`dir_enum` | `dirhead.c` `names.c` `attrs.c` `dir.c` | 目录载荷 `[32 B 头][条目区][属性区]`；条目头 60 B、属性记录 152 B；枚举带**分页游标** |
| `dir_remove`／`dir_rename`／`dir_link` | `dir.c` | 墓碑（保留槽位尺寸）；同父/跨父改名**同一事务**；硬链接指向**既有主体** |
| `dir_set_program_folder` | `dir.c` | 用槽里的 `parent`/`attrs_slot` **按主体匹配**定位条目（无需反向指针） |
| 文件面九条 | `file.c` | `file_open/close`、`get/set_attr`、`seek`、`ioctl`、`read`、`truncate`、`write`；数据放**对象载荷内**（`[40 B 头][16 B 块头][数据…]`；B8 起文件头 40 B、地址域 u64），更大 ⇒ **独立簇块 + 位置映射**（`map_version == 1`）。**批 R1-v1退役**：内嵌 `next_blk` 的旧数据链**已退役**，`map_version == 0` 且 `first_blk != 0` 的旧字节按 **`CORRUPT`** 拒（单一格式：不认识即坏数据，**不**报 `NOT_SUPPORTED`；**旧卷不再保证可读**，见 `FREEZE.md` §7/§10） |
| 事件两面 | `event.c` | 卷内事件环；`drain` **拷贝不删除**、`ack` 按 `seq` **全有或全无**；高优先 = 坏簇迁移 |
| 进度查询 | `ledger.c` | `progress_query` 只回"最近一次作业记录"，无记录如实 `NOT_FOUND` |
| 句柄槽扩展 | `meta.h` | 槽内加 `parent`/`attrs_slot`/`has_parent`（**共同地基**，见 §8.1 第 2 条） |
| 包内共用 | `meta_internal.h` | `stfs_meta_dir_parent_subject` / `stfs_meta_dir_load`（供 `file.c`/`event.c` 复用） |

**纪律（本包用血换的，已逐条写进代码注释）**：
1. 缓冲里做结构性修改后**必须写回长度/计数**（`entry_bytes` 教训）；
2. 借用 `ctx->obj_scratch` 的路径中，**任何一次"再读对象"都会让前一份缓存失效** ⇒ 需要两份载荷时用**局部缓冲**；
3. 错误路径**必须 `txn_abort`**（否则后续 `-81 TXN_CONFLICT`）；
4. **凡有 `struct_size` 的出参，调用方先置尺寸**（曾致 CI 间歇性真失败）；
5. 不用**魔数句柄**探测（未对齐解引用）；断言之间**必须复位状态**；
6. 新增用例一律**独立测试函数 + 自挂干净卷**（勿整块挪进既有长函数）；
7. 断言优先**直接读回载荷**核对；疑似缺陷先做**最小复现**；
8. `#define` 若被结构体使用，**必须定义在结构体之前**。
9. **"这个名字在不在"只有一个口径**：`dirview_find` / `dirview_next` / `dirview_insert` 必须用
   **同一条可见性判据**（`TOMB | RECYCLE | TREE` 一律对活查询不可见）。2026-12-14 现场：
   `insert` 只跳 `TOMB` ⇒ 回收站条目（`RECYCLE`，名字按设计**保留**）永远占着名字
   ⇒ 同名再建一律 `-45 NAME_CONFLICT`，而 `find`/`enum`/`stat` 全说 `-40 NOT_FOUND`
   （stfs_use 可复现：`create /d/f` → `rm /d/f` OK → `create /d/f` = -45 → `rm /d/f` = -40）。
   驱动侧看到的就是"Windows 侧建不出来、`Test-Path` 却说没有"。
   **槽位复用不跟着放宽**：只有 `TOMB` 槽可复用 —— `RECYCLE`/`TREE` 条目还带着名字、主体与
   属性槽（undelete / 整树删除都靠它们），覆盖它就等于把回收站静默毁掉。

**仍待规范侧追认的设计**：名字层/属性存储（审计 §5.11–§5.12）、文件数据布局（§5.14–§5.14.1）、
事件契约与 `checkpoint` 卷绑定（§5.15–§5.15.1）、分段语义与位段冲突（见《待追认清单》§6）。

## 上下文公开面：POD 前缀 + 不透明尾部（B6，2026-12-15）

`stfs_meta_context_t` 不再公开实现状态，按「稳定头字段 + 不透明尾部」拆开：

- **POD 前缀**（2,916 B）：调用方配置面 + 挂载身份/视图（`struct_size`/`flags`/`storage`/`host`、
  `stage_memory`/`obj_scratch`/`io_scratch`/`pack_scratch` 缓冲指针、`safepath`、`storage_handle`、
  `magic`/`state`/`read_only`/`flags_effective`、`view_snapshot`/`view_subvol`、`recycle`、
  `payload_bytes`/`tables_present`、`subject_row_memory`/`subject_row_bytes`、`journal`/`journal_bytes`/`journal_ready`、
  `cooling_gate`、`lease_owner`/`lease_held`、`map_validate_*`、`commit_flush`/`durable_unproven`、
  `handle_slots`/`handle_capacity`、`ledger`、`status`、`lock_count`）。
- **不透明尾部** `unsigned char opaque[104096]`：事务/主体表/分片链/快照表/子卷表、统计、事件环、
  日志桥回调、字节范围锁表、配额表、目录名索引（task-35）、USN 环（I7）、提交点组状态（task-210）等实现状态。
  `sizeof(stfs_meta_context_t)` 仍等于完整上下文（107,336 B，8 字节对齐）——现有按 `sizeof`
  分配/偏移的调用方（05 / 驱动 / 工具）不用改；新调用方用 `stfs_meta_context_size()` /
  `stfs_meta_context_align()` 取尺寸与对齐。
- 内部完整布局只在 `meta_internal.h` 的 `stfs_meta_ctx_internal_t`；包内访问经
  `stfs_meta_ctx_i(ctx)`。前缀逐字段偏移、opaque 起点与字节数均由静态断言钉死
  （opaque 少 1 字节即编译失败，不靠结构尾填充兜底）。
- 跨包只读视图（诊断/工具；借用内部存储，句柄失效即失效）：`stfs_meta_stats(volume)`（已有）与
  `stfs_meta_subject_table_of` / `stfs_meta_subject_chain_of` / `stfs_meta_snapshot_table_of` /
  `stfs_meta_subvol_table_of`（新增）。
- 仍在前缀的观测字段（05 直接读/写且本批不动 05）：`journal`/`journal_ready`、`lock_count`、
  `ledger`、`status`。

## 消费面声明（2026-12-14）

下列导出**属包内内部面**（有包内/跨包 .c 调用点，但驱动/tools 不直接消费；
驱动对应能力走 stfs_api_v1_t 的对应成员或 stfs_kernel_v1_t）：

stfs_meta_lease_query、stfs_meta_volume_status、stfs_meta_alloc_walk_paged、
stfs_meta_ledger_repair、stfs_meta_txn_state、stfs_meta_txn_stage_write、stfs_meta_recycle_effective、
stfs_meta_tree_delete、stfs_meta_tree_percolate、stfs_meta_tree_pending（b）。
（`stfs_meta_stats` 2026-12-15 起已由工具/合练改走公开只读入口，见上节。）
（`stfs_meta_file_map_load_cap` 2026-12-21 流式化（d32b832）后无库内消费者，2026-12-24 已删声明/实现退役；不进本清单。）

分类与每条依据：docs/API-CONSUMER-CLASSIFICATION-2026-12-14.md §4。

## task-203 覆盖写快路 + R4 主副本自动重建（2026-12-16）

- `file_overwrite_fast`：同尺寸纯覆盖只重写被写区间涉及的块（`STFS_META_OW_FAST` 默认 1；
  `-DSTFS_META_OW_FAST=0` 逐字回旧路）。宿主镜像 4 MiB 文件 4 KiB 覆盖：设备写 45→9、
  写字节 4,253,696→36,864、读字节 4,605,952→271,360，读回 SHA256 两臂逐字相同。
- `ledger.c` R4：主总账损坏且可写/非视图挂载 ⇒ `volume_open` 用受信副本自动重建主副本。
- 读数与判据：`docs/TASK203-DURABILITY-LANDING-2026-12-16.md`。

---

### R-27 Step D1a：两段式 file_write（prepare_begin / data / commit / abort，2026-12-31）

**为什么**：把 `file_write` 的元数据短锁段与数据写段拆开，为驱动侧并发拷贝/乱序完成做准备。本批只落
40 的包内 SPI（`meta_internal.h`）与单测；公开 ABI、盘格式、旧写路径行为不变，05/驱动 D1b 才接线。

```c
uint32_t stfs_meta_file_write_prep_bytes(uint32_t max_write_len);
stfs_status_t stfs_meta_file_write_prepare_begin(stfs_handle_t volume,
        const stfs_write_options_t *opts, void *token, uint32_t token_bytes,
        stfs_meta_write_prep_result_t *out);
stfs_status_t stfs_meta_file_write_prepare_data(stfs_handle_t volume, void *token,
        const stfs_write_options_t *opts);
stfs_status_t stfs_meta_file_write_commit(stfs_handle_t volume, void *token,
        stfs_write_result_t *out);
void stfs_meta_file_write_abort(stfs_handle_t volume, void *token);
/* D1b 补：能力自述（caps/max_write_len/max_runs/token_bytes_hint），05 file_write_prep_info 读它 */
stfs_status_t stfs_meta_file_write_prep_info(stfs_meta_write_prep_info_t *out);
```

**状态机**：`EMPTY → RESERVED → DATA_READY → COMMITTED / ABORTED`（prepare_data 失败置 `FAILED`，由 abort 释放）。

**契约与边界（逐条被 `test_write_prep_d1a` 钉住）**：
- token 由调用方提供（不扩 `stfs_meta_context_t`、不加全局表）；**H-262**：`file_write_prep_bytes` 返回
  `sizeof(stfs_meta_prep_token_t) + 128KiB staging`（`STFS_META_PREP_BATCH_BYTES`；token 结构含 task-269 追加的
  内容捷径 note 快照 8×4K=32KiB，`token_bytes_hint` 实测 **175,480 B**（token 44,408 B + staging 131,072 B），
  总 ≤ 驱动 `PrepApply` 上限 262144 B），
  覆盖 1MiB 写 / 260 块 / 64 run 段；使用 4KiB 簇。只有 `prepare_data` 在锁外执行（只用 token 私有 2×4KiB scratch
  + token 尾部 staging（每 token 独占，不共享 ctx scratch）、挂载期只读字段、30 可重入簇写/读入口）；
  **H-262/H-266** append 与覆盖写的连续满块按最多 32 簇（128KiB，与旧 `append_fast`/`overwrite_fast` 批写同口径）用
  `stfs_st_write_clusters_headed` 批量写，尾块重建/尾偏块/跨写边界 RMW 块仍逐块写；批写失败退单簇重试。
  begin/commit/abort 持既有外部串行化（驱动 lib_lock / host 单线程）。
- 支持形状仅两类：纯追加（尾块非块边界时整块 CoW 重建，`TAIL_REPLACE`），与等长覆盖（`new_size == old_size`）；
  其余（空文件首次写、稀疏、跨 EOF 增长、多段、offset>EOF、快照/refcount、>4KiB 簇等）返回 `NOT_SUPPORTED`，
  调用方回退旧同步写。
- begin 校验参数/权限/槽位/锁，pending 提交组存在 ⇒ `BUSY`；申请预留簇并记入 token runs（失败回收并清
  unwritten）；配额闸门在增长时检查。
- prepare_data 对 append 尾块先 `read_ex` 读旧尾块校验 used，再合并旧数据与新字节以 `FRESH` 写新簇（单簇）；其余连续满块
  按 H-262 批量写；
  覆盖部分块先 `read_ex` 校验旧块 used，合并新字节后写；完全覆盖块直接写；失败置 `FAILED`（等 abort 释放）。
- commit 的 D5 校验按**本文件事实**（mount_seq、槽位/句柄身份与 file_id、旧 fh 的 map/first_blk/map_blk/
  flags/block_count、`at.size_bytes == old_size`），不比较全局 txn_id/cache_epoch（允许同一波并发 commit）；
  不符 ⇒ `BUSY`（token 保持 `DATA_READY`，调用方 abort）。通过后复用 append/overwrite 快路径的 prep 模式：
  `prep_load_ext` 装入预留 runs，只做映射/头/属性/事务提交；尾块替换登记 `UNDO_NEW_EXTENT`/`UNDO_NEW_MAP`/
  `EXTENT_OLD`；失败按 `prep.released_upto` 释放剩余 runs 并清 unwritten。
- abort 释放 RESERVED/DATA_READY/FAILED 的全部预留簇（逐 run，失败计入 `stats.orphan_clusters`）并清 unwritten。
- commit 成功/失败与 abort 都会经 30 `stfs_st_unwritten_consume_range` 清理已预留簇的 unwritten 标记（持锁内）。

**验证**：`python 40-元数据引擎/build.py` ⇒ **11654 项 / 0 失败**（旧 11409 + 新增 245；compress 267/0）；
六阶段全绿；`verify_freeze.py` 通过；`verify/wired-baseline.txt` 删除 D0 预登记的 3 个已消费符号。

**未覆盖**：驱动/05 接线与 ROB 属 D1b；宿主崩溃模拟只验证旧数据/extents 完好与重挂载卷可用，
70 分配器/journal 重建回收的回归放在后续驱动/VM 阶段。
