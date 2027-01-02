# 30 · 存储抽象层 — 实现说明

> 本文件是**代码层**说明（怎么实现的、为什么这么实现）。
> 规范层看 meta 仓的 [`开发包.md`](https://github.com/arrow1031/stoa/blob/main/StFS开发包/30-存储抽象层/开发包.md)；
> 全局约束看 [`10-公共约定`](https://github.com/arrow1031/stoa/blob/main/StFS开发包/10-公共约定.md)；
> 对外 C ABI 看本仓子模块的 [`stfs.h`](../fs-api-design/stfs.h)。
>
> **状态**：`AC-30.1` ~ `AC-30.10` 全部通过（测试 **989 项检查 / 0 失败**，Windows 宿主；
> 尾巴流 W1/W2 新增 53 项：**簇级坏道查询 `stfs_st_cluster_is_bad()`** 与
> **盘面物理区域划分 `stfs_st_zone_plan()`**，见 [`FREEZE.md`](FREEZE.md) §0.2 与 §6；
> 随后新增 42 项：**只读挂载下淘汰脏片时"无写权限 ≠ 位图不可信"**（② 面闭合），
> 见 [`FREEZE.md`](FREEZE.md) §7 与下文 R-9）。
> **冻结基准、验证证据与变更策略**见 [`FREEZE.md`](FREEZE.md)。
> **依赖面**：包 20（兼容层与安全路径）的 `safepath.h`、`stfs_disk_layout.h` 与
> `stfs_sp_get_safepath_v1()` 入口——三者均已冻结，本包**只引用、不复制**。

---

## 一、怎么构建与验证

```bash
# 依赖：Python 3.8+ 与 zig（ZIG 环境变量 / PATH / <仓库根>/.tools/ziglang/）
# 需要 stfs.h：初始化 fs-api-design 子模块（git submodule update --init）
python 30-存储抽象层/build.py --clean       # 六阶段：编译/测试/UEFI/交叉链接/静态检查/双编译
python verify/run_all.py                     # 实现仓全部包一起验（20 + 30）
python 30-存储抽象层/verify_freeze.py        # 冻结前机械核验（需 meta 仓在场）
```

六阶段与包 20 完全一致（共享库 `verify/stfs_pkg.py`）。本包比包 20 多两个声明字段：

| 字段 | 取值 | 作用 |
| :--- | :--- | :--- |
| `includes` | `["20-兼容层与安全路径"]` | 把包 20 目录加进 `-I`，直接 include 其冻结头（依赖方向：低编号 → 高编号） |
| `link_only` | `["20-.../safepath.c", "20-.../safepath_crc32c.c"]` | 测试要真跑包 20 的 L4 实现与 CRC32C；它们**不算本包交付面**，不进本包的编译/扫描清单 |

> 这两个字段是本次动作对**共享设施**的扩展（`verify/stfs_pkg.py`）：包 40/50/70/A0/B0 都会依赖前序包，
> 同一个需求不该每包各造一次。扩展同时修了一处**误报**：分配器符号扫描原先是裸子串匹配，
> 而 `reallocated_sectors`（`stfs_device_health_t` 的合法字段）含子串 `realloc`——
> 现要求符号前后不是标识符字符，真实符号（`malloc`/`realloc@plt`/`operator new`）仍全部命中。

---

## 二、文件清单（交付物映射）

| 文件 | 开发包要求的交付物 | 说明 |
| :--- | :--- | :--- |
| [`storage.c`](storage.c) | `storage.c` | 设备管理、簇 ↔ LBA 换算、簇/字节读写、读错误触发的写修复、保留空间闸门、批量提交与 ring 适配 |
| [`storage_crc.c`](storage_crc.c) | `storage_crc.c` | 簇头 CRC32C 与小端读写；**CRC32C 本体复用包 20**，本文件只管"覆盖哪一段" |
| [`storage_badsector.c`](storage_badsector.c) | `storage_badsector.c` | 分片式坏道位图（缓存/世代号/写穿）、上报处置、扫描重扫 |
| [`storage_smart.c`](storage_smart.c) | `storage_smart.c` | S.M.A.R.T. 归一化、阈值与事件上报、能力位、NAND 冻结桩 |
| [`test/`](test/) | `test/` | 错误注入设备（坏道列表 / LBA 轨迹 / S.M.A.R.T. 桩）+ `AC-30.*` 测试 |
| [`storage.h`](storage.h) | （新增） | 包内公共头：几何、上下文、IO/批量/位图/健康接口、包内共享符号 |
| [`stfs_storage_layout.h`](stfs_storage_layout.h) | （新增） | **磁盘格式 v2 追加**：簇头、坏道位图分片、几何常量（含静态锁定断言） |
| [`build.py`](build.py) | （新增） | 构建 / 测试 / 静态检查一体脚本 |
| [`verify_freeze.py`](verify_freeze.py) | （新增） | 冻结前机械核验（与 `build.py` 共用一份 `SPEC`） |
| [`FREEZE.md`](FREEZE.md) | （新增） | 冻结记录：基准、证据、已知边界、冻结后变更策略 |

---

## 三、本层在分层中的位置

```
┌ 40 元数据引擎 / 50 日志 / 70 分配 ── 只按簇号寻址，看不到 LBA 与校验和
├ 30 存储抽象层（本包） ── 簇 ↔ LBA、簇头 CRC32C、坏道位图、设备管理、批量提交、S.M.A.R.T.
└ 20 兼容层与安全路径（L4）── 扇区读写（硬性 100 ms 超时 + 快速重试 + 两段式失败模型）
```

**依赖面只经冻结接口**：

| 依赖 | 用途 |
| :--- | :--- |
| `stfs_disk_layout.h` 常量 | 默认几何的数据区起点、副总账推导、隔离带宽度（**不自建副本**） |
| `stfs_sp_get_safepath_v1()` | 本层**唯一的扇区 IO 入口**：超时、快速重试、两段式失败模型全部由 L4 提供 |
| `safepath.h::stfs_sp_device_t` | 容量探测（`capacity_sectors`）与设备句柄模型 |
| `safepath.h::stfs_sp_crc32c()` | CRC32C 本体（Castagnoli；软件/硬件两条路径已由 AC-20.13 交叉验证） |

**为什么经入口表而不是直接链接内部符号**：包 20 的入口表是它对外承诺的稳定面；
L4 的两段式写语义（`quick_retry_succeeded` / `supplement_registered`）是**必须由本层正确消费**的事实链，
直接调内部 `static` 函数拿不到，也会把两个包的实现耦死。本层消费规则见 §六 R-5。

---

## 四、磁盘格式 v2 追加（本包定义的部分）

分区内的固定偏移区（兼容区 / 主总账 / 引导表 / 事件区 / 副总账）由包 20 定义并冻结，本包不改；
本包只追加**簇头**与**坏道位图**两样（设计稿 §二.2 / §十一.2）。

### 4.1 簇头与校验和

```
簇 = [CRC32C 头部 8 B][簇载荷 cluster_size - 8 B]
       ├ crc32c (4 B, 小端，覆盖载荷)
       └ flags  (4 B, v1 恒 0，读取时忽略未知位)
```

| 常量 | 值 | 说明 |
| :--- | ---: | :--- |
| `STFS_STORAGE_FORMAT_VERSION` | 1 | 本层格式版本（与包 20 的 `STFS_DISK_FORMAT_VERSION` 同属**盘上格式家族**）。★ B8（2026-10-07，人类裁定"未发布，不做多版本"）由 2 统一为 **1**，与 API 侧 `STFS_FORMAT_VERSION_STORAGE` 对齐；位图记录尾部追加 `epoch` 的成因见 R-8 |
| `STFS_ST_SECTOR_BYTES` | 512 | 扇区字节数（单位换算用） |
| `STFS_STORAGE_CLUSTER_HEAD_BYTES` | 8 | 簇头宽度 = `sizeof(stfs_storage_cluster_head_t)` |
| `STFS_STORAGE_DEFAULT_CLUSTER_SIZE` | 4096 | 默认簇大小（设计稿 §二.2：4 KB，可 16/64 KB） |
| `STFS_STORAGE_MIN_CLUSTER_SIZE` / `MAX` | 4096 / 65536 | 只允许三档：4096 / 16384 / 65536 |

载荷 = 簇大小 − 簇头（4088 / 16376 / 65528）。**上层看到的载荷空间是连续的**：
字节偏移 N → 簇 `N / payload`、簇内 `N % payload`；簇头由本层维护，不暴露给上层
（`INV-4`：本层只搬簇、算/验校验和，不解释载荷语义）。

**为什么簇头是 8 B 而不是 4 B 或整扇区**：① CRC32C 本体只 4 B，头做成整扇区白白吃掉 12.5% 容量；
② 按 `10-公共约定` §8，跨 ABI 边界结构体一律 `STFS_ALIGN8`，而 8 字节对齐的结构体 sizeof 必为 8 的倍数，
裸 4 B 结构体在该约束下不成立（强行 pack 会破坏更要紧的对齐约定）；③ 8 B 只占 4 KiB 簇的 0.2%，
还留出 4 B 供后续版本（如增补校验档位）使用。

### 4.2 策略常量（本层声明，编译期可核对）

| 常量 | 值 | 说明 |
| :--- | ---: | :--- |
| `STFS_STORAGE_EMERGENCY_RESERVE_PERMYRIAD` | 500 | 紧急保留比例 = 5%，**万分比整数**（`10-公共约定` §2：比例一律万分比，禁浮点） |
| `STFS_STORAGE_PERMYRIAD_BASE` | 10000 | 万分比基数（计算保留量向上取整用） |
| `STFS_STORAGE_MAX_SEGMENTS` | 4 | 几何最多段数（默认几何用 2 段） |

### 4.3 分区级坏道位图（分片式）

```
位图区 = [ 头部 1 扇区 ][ 分片 0 (2 扇区) ][ 分片 1 (2 扇区) ] ...
分片记录 = [ 头部 48 B ][ 位数据 512 B ][ CRC32C 4 B ][ 保留 460 B ] = 1024 B
```

| 常量 | 值 | 说明 |
| :--- | ---: | :--- |
| `STFS_STORAGE_BITMAP_COVER_SECTORS` | 4096 | 每分片覆盖的**介质**扇区数（2 MiB） |
| `STFS_STORAGE_BITMAP_BITS_BYTES` | 512 | 每分片位数据（4096 位，1 位 = 1 扇区） |
| `STFS_STORAGE_BITMAP_SHARD_SECTORS` | 2 | 每分片占用的磁盘扇区数 |
| `STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES` | 1024 | 每分片记录字节数（= 2 扇区，整块读写不撕裂） |
| `STFS_STORAGE_BITMAP_HEADER_SECTORS` | 1 | 位图头部扇区数 |

| 结构 | 大小 | CRC32C 覆盖 | 关键点 |
| :--- | ---: | :--- | :--- |
| `stfs_storage_cluster_head_t` | 8 B | —（它**是**校验和） | `crc32c` + `flags` |
| `stfs_storage_bitmap_header_t` | 72 B | `[0, 68)` | 魔数 / 版本 / 自描述 `region_lba` / `shard_count` / `cover_sectors` / `epoch` / `needs_rescan` |
| `stfs_storage_bitmap_shard_t` | 1024 B | `[0, 560)`（头部 48 + 位数据 512） | `shard_index` / 世代号 / `epoch` / `bad_count`（冗余核对项） |

`STFS_STORAGE_FORMAT_VERSION` = **1**（★ B8，2026-10-07 统一；此前为 2）：位图头部与分片记录
**尾部追加** `epoch` 这一形变的成因见 R-8。**版本号不再承担"区分新旧"的职责**——不可信镜像
一律由三重自描述判据（头部 `struct_size` / `epoch == 0` / CRC32C）识别 ⇒ 重建并置
`needs_rescan`，**不阻断挂载**；`version` 不符同样只需重建（安全方向）。

**位图的可信前提**：`ctx->bitmap_needs_rescan == 0`（盘上头部的同名标志位）。
为 1 时表示位图已被重建/尚未重扫，分配决策前必须先 `stfs_st_bad_sector_scan()` 跑完一轮
（跑完会自动清标志并同步头部）；**不得把"需要重扫"的位图当作"没有坏道"**。

**位图是派生数据，不是权威**（开发包 30 常见坑 3）：镜像带魔数 + CRC32C，且 `bad_count`
与位数据的实际置位数必须一致；任一不符即视为损坏。损坏时的处置是**重建**（必要时从扫描重建），
**绝不让卷挂载失败**——`stfs_st_open` 在头部不可读/不可信/不可写时都不返回错误，而是置
`bitmap_rebuilt > 0` 与 `bitmap_needs_rescan = 1`（可观测，不静默）。

**分片 = 责任主体**：`STFS_SUBJECT_BAD_SECTOR_SHARD`（`a` = 分片号，`b` = 0，带该片世代号）。
一片变更只递增该片世代号、只失效该片缓存（AC-30.5 用盘上记录逐字节比对钉住这一点）。

---

## 五、几何：簇空间 ↔ 介质 LBA

```c
typedef struct stfs_st_segment { uint64_t start_lba; uint64_t sectors; } stfs_st_segment_t;

typedef struct stfs_st_geometry {
    uint32_t struct_size, cluster_size, segment_count, bitmap_sectors;
    stfs_st_segment_t segments[STFS_STORAGE_MAX_SEGMENTS];   /* 最多 4 段 */
    uint64_t bitmap_lba, partition_sectors;
} stfs_st_geometry_t;
```

**几何由调用方给出**（包 40 从总账读出后填入）：卷级布局的权威是总账与分配器，
本层若自行"发明"布局，就会与 40/70 各说各话。`stfs_st_geometry_default()` 只是**引导默认**
（还没有总账可读时，以及本包测试用）：

| 段 | 范围（相对分区起始，单位 512 B 扇区） |
| :--- | :--- |
| 段 A | `[67393, secondary − 1024)` —— 紧接冻结布局的紧急借用区 + 隔离带 |
| （避开） | 副总账 + 副总账引导表（分区中部） |
| 段 B | `[secondary + 513 + 1024, bitmap_lba − 1024)` |
| 位图区 | 分区尾部：`bitmap_sectors = 1 + ceil(分区扇区 / 4096) × 2` |

- `STFS_STORAGE_DEFAULT_DATA_START_LBA` = **67393**：等于包 20 注释里的 `secondary_min`，
  头文件用静态断言把它钉在冻结常量上（借用区 + 借用扇区数 + 隔离带），**不是**一个漂移的字面量；
- 副总账起点用**容量推导**（与包 20 一字不差）：`(total / 2) & ~1023`；
- `STFS_STORAGE_MAX_SEGMENTS` = **4**：默认几何天然是 2 段（绕开中部副总账区）；
  单段几何会让一半分区不可用，而"让本层自己跳过中段"就是把布局知识塞进本层——都不取；
- 段按**整簇**取整，余量留作对齐带；段间重叠、越界、压到冻结元数据或位图区一律 `INVALID_ARG`；
- 簇号是 **`stfs_cluster_t`（= u64）**（B7 收口；旧 u32 簇号天花板 ≈16 TiB 已拆除；
  段簇号只保留 **u64 加法回绕**判据）。**下一个**容量天花板是**位图分片索引**的 `uint32`
  计数（≈**8 PiB**，见 `storage.c` 几何规划入口的 `partition_sectors > UINT32_MAX × COVER_SECTORS`
  判据）——那属「派生索引」宽度而非簇号宽度，按「一项一动」**不并入 B7**（裁定项 R3）。

---

## 六、实现决策记录

### R-1 只用冻结入口做扇区 IO，且"读失败"与"校验失败"严格分开

- 所有扇区 IO 都经 `stfs_sp_get_safepath_v1()` 的 `sector_read` / `sector_write`；
  超时、快速重试、两段式写语义、事件补充登记全部由 L4 提供，本层不重造。
- **读失败**（设备报错：超时/不可读）与**校验失败**（读到了但 CRC 不符）在内部用
  `ST_LOAD_DEVICE_ERROR` / `ST_LOAD_CRC_FAIL` 两个不同结果区分（开发包 30 常见坑 1）：
  前者的修复动作是**重映射**（写一次），后者是**重建**（重映射没有意义）。
  对外分别映射为设备错误码与 `STFS_ERR_CORRUPT` + `bad_cluster` / `bad_lba` / 期望与实际 CRC。

### R-2 低优先事件**不经 L4** 登记（跨包边界实证）

开发包 30 要求在 S.M.A.R.T. 恶化时"登记事件（不是静默干活）"，
`STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING = 10`。而包 20 的 L4 `event_append`
只接受**高优先**事件（`STFS_EVENT_IS_HIGH_PRIORITY`，见其实现与 `INV-1`：低优先事件的排队调度属上层策略），
kind = 10 是偶数 → 低优先 → 传进去会被 `STFS_ERR_SAFEPATH_FORBIDDEN` 挡下。

**处置**：本层把低优先事件交给宿主回调 `stfs_st_host_fns_t::event_notify`（由上层决定登记到哪，
例如包 50 的事件队列）；未提供回调时如实回报 `event_notified = 0` / `notify` 不被调用，
**不假装登记成功**。AC-30.7 里正面钉住了这条边界（直接调 L4 `event_append` 登记 kind = 10 → `FORBIDDEN`）。

> 这是一处**规格冲突的显式处置**而不是各自解释：L4 的职责边界（包 20）与包 30 的登记要求
> 在 kind = 10 上不兼容，故按 `INV-1` 把登记点移到上层回调；若将来裁定低优先事件也可入 L4，
> 只需把回调实现接回 L4，本层接口不变。

### R-3 部分簇写要求目标簇"可信"，全 0 簇视为未写入

部分簇写（非整簇）必须读-改-写，而重算 CRC 会把"损坏"静默变成"有效"（`INV-4` 的对偶面：不得替上层掩盖损坏）。
故规则是：目标簇校验有效 → 改；**整簇全 0** → 视为未写入（格式化态），借这次写初始化；
其余（非 0 且校验不符）→ `STFS_ERR_CORRUPT` 拒绝。该判定**与调用方的 `verify` 档位无关**
（读-改-写的前提不能由调用方选掉）。整簇写无需读-改-写；空簇在**读**侧仍然是 `CORRUPT`
（"未初始化"与"校验通过"不是一回事）。

### R-4 簇工作区由调用方提供（`INV-2`）

簇头 8 B 不是扇区对齐的，所以"读整簇"必须先落到一个 `cluster_size` 缓冲再验 CRC、再取载荷；
部分簇写同理。让本层自备缓冲就等于偷偷分配（`INV-2` 禁止），故 `cluster_scratch` 由调用方提供。
位图缓存同理（`cache_memory`，**必须 8 字节对齐**——槽内存就是盘上记录，本层按结构体访问；
对齐不足时 `open` 明确返回 `INVALID_ARG`，不做"偷偷拷到内部缓冲"的兜底）。

### R-5 终局写错误映射：与包 20 逐条一致的**有意**复制

`st_map_write_error()` 与包 20 README §四的终局写错误映射逐条相同。为什么不复用：
包 20 的映射函数是 `static`（不是导出面），而该包已冻结、不得为包 30 加导出。
复制被 AC-30.3 钉住：**读错误触发的修复写失败必须返回写类错误**（`DEVICE_WRITE_PROTECTED` /
`INTEGRITY_UNCERTAIN`），不是读类（`TIMEOUT` / `CORRUPT`）——两张表一旦漂移，该 AC 立刻红。

两段式写语义的消费规则（`stfs.h` 的 `sector_write` 返回值表是唯一权威）：

| L4 返回 | 本层判定 | 记账 |
| :--- | :--- | :--- |
| `STFS_OK` | 写已生效 | 正常 |
| `QUICK_RETRY_DONE`（-130） | **写已生效**（负值只表示"声明了重试"） | `quick_retry = 1` |
| `EVENT_LOG_EXHAUSTED` / `APPEND_UNCERTAIN` | 写已生效，但补充未登记 | `integrity_gap = 1` |
| 其余终局错误 | 未生效或"可能写了一半" | 映射为写类错误 |

**防双写铁律**：除"两次均失败"外任何返回下都不得重发同一写请求——本层从不重发。

### R-6 紧急保留闸门是三层语义（`INV-8`）

```
物理上限： bytes ≤ capacity − used                       否则 NO_SPACE
常规写入： bytes ≤ (capacity − used) − reserved          否则 NO_SPACE
紧急借用： bytes ≤ 常规上限 + (reserved − emergency_used) 否则 EMERGENCY_RESERVE_CONSUMED
```

- 常规上限减的是**保留总量**而不是"未借用的保留量"：已借出的保留已经计进 `used_bytes`，
  再按剩余量减会把它第二次算成可用空间；
- 检查发生在**分配之前**（开发包 30 常见坑 4）：AC-30.6 断言"95% 水位 + 常规申请"时
  设备侧**一个字节都没写**；
- 原地写（`account_bytes = 0`）不受闸门约束——它不申请新空间；
- 已用量由分配器报告（`stfs_st_space_set_used`）：空闲空间是包 70 的权威，本层不猜。

### R-7 批量提交的边界：顺序由本层保证，opcode 表不归本层

- `stfs_st_batch_run()` **严格按数组顺序执行**，不重排；同一批次内顺序落盘（AC-30.8 用设备侧
  LBA 轨迹逐条断言，故意让提交顺序与 LBA 顺序不一致）。
- ring 适配只做"**机制**"，不做"**语义**"：槽位载荷的解码交给调用方回调
  （opcode 表属 L3 / 包 80，`INV-1` 的同构做法）。本层负责的是：
  只执行 `COMMITTED`、执行前用槽位 `crc32c` 校验载荷（不符则拒绝执行）、执行后置 `ACKED`、
  `acked_seq` **取已确认的最高序号（可跳跃）**、`WRITING` 一律不读不碰。
- v1 单线程（`10-公共约定` §10 的安全默认）：不引入原子操作；跨进程 ring 的屏障语义属未定项，本层不发明。

### R-8 位图分片的可信性只依赖**盘上事实**（自查中查实并修正的真实缺陷）

**缺陷**：v1 用"本次挂载是否重置过整区位图"（`bitmap_reset`）判断分片镜像能不能用。
后果：只要本次挂载重置过位图（**每个刚格式化的卷都是**），位图缓存一旦淘汰某片，
该片重新装载时就**不再读盘**、被当成空片——同一挂载内刚登记的坏道会凭空消失。
4 片以内的登记不触发淘汰，所以 AC-30.5 与 AC-30.4 都发现不了它；
补上"一次登记跨 10 片、缓存只有 8 槽"的用例后立刻暴露（10 片全部读回为空）。

**修正**：把"这一片镜像属于哪一代位图"写进盘上记录——头部与分片各带 `epoch`，
分片仅在 `epoch == 头部 epoch` 且其余自洽时被采信；重置整区时把 epoch 递增
（`旧值 + 1`），旧镜像自然失效，**不需要逐片写零**。于是可信性判断与会话状态彻底解耦。
格式因此从 v1 升到 **v2**（尾部追加字段，MINOR）；旧镜像被版本检查判为无效 → 重建（派生数据，
且置 `needs_rescan`），不阻断挂载。

**为什么不是"内存里再记一个已落盘分片位图"**：那要按 `shard_count` 分配内存，违反 `INV-2`
（内存必须由调用方给）。把代次放到盘上是零内存、且跨挂载自洽的做法。

**代价（显式取舍）**：头部一旦损坏，全部旧分片的代次都对不上，坏道知识整体作废、
必须重扫一轮才能重建——这与"宁可重扫、不可错信"的取向一致，且如实置 `needs_rescan`
让调用方看得见；反过来，若头部完好（正常挂载），分片照旧直接采信，不多付任何代价。

**同时确立的契约**：`bitmap_needs_rescan == 0` 才是"位图可信"的前提；为 1 时必须先跑完一轮
`stfs_st_bad_sector_scan()`（跑完自动清标志并同步头部），**不得把"需要重扫"当成"没有坏道"**。

### R-9 只读挂载下的缓存淘汰：**无写权限 ≠ 位图不可信**（自查中查实并修正的真实降级）

**降级**：位图缓存只有 8 槽而分片数远大于 8，因此任何第 9 片的装载都要走 LRU 淘汰，而淘汰
**脏**槽要先落盘。只读挂载（或宿主声明介质写保护）下，盘上镜像不可信的分片会被
`st_shard_load()` 按"空片"重建并置脏；淘汰它时落盘必然被写权限闸门拒（`READ_ONLY` /
`DEVICE_WRITE_PROTECTED`），原实现**把这个拒绝直接返回给调用方**——于是一次普通查询就变成
"查不到任何簇是否坏"（`NOT_SUPPORTED`/错误码），调用方只能退回"整卷坏道不可判定"。
典型现场：只读窗口里跑"整卷坏道判据"时，前 8 片可查、其余 22573 个簇一律查不到。

**为什么这是降级而不是"如实报错"**：位图是**派生数据，不是权威**（§R-8）。且只读会话内
**不可能新登记坏道**——`stfs_st_bitmap_mark()` 一进门就被写权限闸门挡住（`AC-30.10`）。
所以被淘汰的脏槽**只可能**来自"盘上镜像不可信 ⇒ 按空片重建"这条分支，它承载的事实恰恰是
"**没有已知坏道**"，与"淘汰后丢掉它"完全等价。把"介质不许写"说成"位图不可信"，违反 `R2`
的对偶面：**已知为无**同样不得被降级成"不可判定"。

**修正**（`st_slot_alloc()`）：落盘前先**快照**本次挂载的写权限；**仅当**快照显示
"挂载已声明无写权限"时，照常淘汰该脏槽，并把 `stats.bitmap_evict_unpersisted++`、
`bitmap_needs_rescan = 1`（"本次事实未经持久化"对人可见）。其余一切落盘失败——超时、CRC、
一般设备错误，以及"挂载自认可写、介质却真的写不动"——**一律原样传播**，绝不掩盖。

**为什么快照必须在落盘之前取**：`st_slot_persist` 失败自身可能把 `ctx->write_protected` 粘住
（设备拒绝写 ⇒ L4 记住事实，见 `AC-30.10` 的 (C) 段）。若失败之后才读该标志，就会把"本次真的
新登记了坏道、可是写不动"误判成"挂载本来就不许写"，从而吞掉真实失败——**那才是真降级**。

**契约**：`bitmap_evict_unpersisted > 0` 表示"有脏片未经持久化就被丢弃"，配合
`bitmap_needs_rescan` 一起看；**它不表示位图不可信**，调用方仍可照常查询（此时答案的语义是
"没有已知坏道"，且盘上事实可能在下次可写挂载时被重扫覆盖）。

### R-10 「没有已知坏道」≠「不知道有没有坏道」（**设计认知**，2026-11-11）

这两件事在代码里长得一模一样（都是"查询返回 `bad == 0`"），混同它们就是最典型的**假绿**：

| 你看到 | 可能的事实 A | 可能的事实 B |
| :--- | :--- | :--- |
| `stfs_st_is_bad_sector() == 0` | 位图可信，这一扇区**确实没坏** | 位图**没有这份知识**（未启用 / 待重扫 / 脏片丢失）⇒ **不知道** |

**判据**：只有 `stfs_st_bitmap_status().trusted == 1` 时，A 才是结论；`trusted == 0` 时
"BAD 条目为空"**不得**被当成"介质没问题"——分配器必须给条目置
`STFS_ALLOC_FLAG_BITMAP_UNTRUSTED`（"不得据此丢弃/复用簇"）。

**最反直觉、也最容易被写错的一条**：**全新卷上 `trusted` 必然是 0**。
首次挂载时位图是"**重建出来的空表**"，不是"扫出来的"——所以"新盘没有已知坏道"这句话
在语义上是空的。要拿到可信答案，必须先跑完一轮 `stfs_st_bad_sector_scan()`（跑完标志清零并落盘）。
这不是实现缺陷，是**派生数据**的必然性质；把它写成"新卷直接可信"才是缺陷（会让首次挂载后的
整盘坏道判据变成一句空话）。

> 这条由 AC-30.16（`test/test_main.c` 的 `test_ac30_16_bitmap_status`）钉住，段 A 就是断言
> "全新卷 ⇒ `trusted == 0`"；双向变异（`trusted` 恒 1 / 恒 0）各自被抓。

### R-11 flush 必须报**真实写入字节**（"恒 0 的字段比没有字段更坏"，2026-11-12）

API 的 `stfs_flush_result_t` 有 `bytes_flushed`，而本层的 `stfs_st_flush_result_t`
此前只有 `{struct_size, shards_written, device_barrier, reserved0}` ⇒ 装配层只能把
`bytes_flushed` 填成**恒 0**。调用方读 0 会得出"这次刷盘写了 0 字节"，而**没有任何判据会红**
—— 这与"接口永远返回非 NULL"同族：**看起来有答案，其实在骗人**（Lead 2026-11-12 裁定：
不许留恒 0 字段）。

**做法**：`stfs_st_flush_result_t` **尾部加性追加** `uint64_t bytes_flushed`
（§14.3：不许插到既有字段之间，否则旧调用方按旧偏移读），口径 =
`shards_written * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`。

**为什么这个乘积是精确值而不是估算**：每个脏分片落盘就是**一条整记录**
（`st_slot_persist` 写 `STFS_STORAGE_BITMAP_SHARD_SECTORS` 个扇区，布局头的
`STFS_STATIC_ASSERT(sizeof(stfs_storage_bitmap_shard_t) == STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES)`
把"2 扇区 == 一条 1024 B 记录"钉死）；写失败的分片**不计入** `shards_written` 且整体返回
错误码（不返回"写了一半"的字节数）。

**相邻脏片合并写不改变这个等式**（2026-12-14 加）：`stfs_st_bitmap_flush` 会把**分片号
相邻**的脏片拼成一段（`st_slot_persist_span`：n 条整记录拼进一段连续缓冲、一次写
n × 2 扇区），但口径仍是**按片**计 —— `stats.bitmap_persists` 与 `shards_written` 都是
"落了几片"，不是"写了几次"，所以 `bytes_flushed = shards_written × 1024` 逐字不变；
"写了几次"看 `ctx->io_write_calls`（设备写次数），两个读数不混。合并只在"暂存装得下"
（`cluster_scratch_bytes / 1024` 条）且**分片号逐片 +1** 时发生，否则逐片写（改前行为）。
这条合并路径**没有进包自测**（`test_main` 仍 1256 项/0 失败）；正确性证据是离线 A/B：
同一份 `test/test_device.c` + 一份临时用例，改前 2 片 ⇒ 设备写 **2** 次、改后 **1** 次，
两片记录的 `shard_index/generation/epoch/bad_count/CRC` 与落盘位置逐条相符，非相邻
（分片 6 与 9）仍是 **2** 次，暂存不足（1024 B）退回 **2** 次。

**为什么不在 `stfs_st_bitmap_flush` 里累加**：那要给它的出参加一个跨 TU 参数，而它是 30 的
**公开面**（改签名要抬 MINOR）；"写了多少字节"只有 flush 的调用方要 ⇒ 在
`stfs_st_flush` 里按上述等式填，**这是唯一一处**把"分片数 → 字节数"换算的地方。

**0 是合法事实**（没有脏分片 = 这次真没写字节），不是"没测"。
**脏片不会凭空出现**：分片是**按需载入**的（`st_slot_alloc`），全新卷上第一次访问某分片时
它是"重建出来的空表" ⇒ 该槽被标脏 ⇒ 下一次 flush 才会写出字节；`bad_sector_report`
那条路是**写穿**的、不留脏片（所以它之后的 flush 报 0 是正确的）。

由 `AC-30.19` 钉住（① 可复算 ② 0 是事实 ③ 写穿后仍报 0）；变异
"把累加那行注掉"**只被判据①抓到**（见 `mutate.py`）。

> ⚠️ **只读卷上 flush 仍返回 `STFS_ERR_READ_ONLY`**（AC-30.10 的既有口径：**明确报错**
> 而不是"什么都不做还返回成功"）。所以"只读卷 ⇒ `bytes_flushed == 0` 且返回码不是错误"
> 这条**不成立**，且**不应**为了让字段好看去改它 —— 只读卷的 flush 语义是"你要求落盘，
> 而我没有写权限"，报错才是真话。

### R-12 读侧修复是**可选升级**，且只对"**应当有数据**"的簇生效（2026-11-13 收窄）

**设计原文 vs 本实现（偏差写清，不留两套口径）**：

- 设计稿 §十一.2 的第三件套是「**写入**触发修复」—— 落地为 `AC-30.13`（介质类**写**失败 ⇒ 登记坏簇，由 70 换簇）；
- 后来补的 `AC-30.3` 是「**读错误**触发写修复」—— 即"读不出来 ⇒ 整簇写一次以触发固件重映射"，
  这是 SCSI/ATA 的常规做法，但**与"写入触发"是两件事**，容易混；
- ⇒ 本层口径：**默认 = 写入触发修复**；`STFS_VERIFY_CRC32C_AND_REPAIR` 是**读侧的可选升级**，
  **不默认、不推荐普通读**使用。

**三道边界（缺一条就会写放大或毁证据）**：

1. 只在**设备读错误**时修（`ST_LOAD_DEVICE_ERROR`）；**簇头 CRC 不符永不修**（那是重建，不是重映射，见 R-1）；
2. **未写簇不修**（`st_cluster_is_unwritten()`）：该簇从未写过 ⇒ 没有内容可救，"读错"也不构成介质坏道证据。
   跳过时**连坏道位图也不写**（位图是持久化状态，为一次探针读留下永久坏道记录属过判；要登记请走显式上报面
   `stfs_st_bad_sector_report(MARK_ONLY)`），读错误与位置（`bad_lba`/`bad_cluster`）**原样上浮**，**零设备写**；
3. 本层**不查分配状态**（分配归 70/40，30 不持分配视图）——"空闲"只能由调用方保证：
   用 `AND_REPAIR` 之前，调用方必须确认**该簇应当有数据**。

**为什么当初会宽**：读错误"尽力读回原内容、读不到写 0 触发重映射"这条协议本身没错，
错在**没问"这簇该不该有数据"** —— 对从未写过的簇它是一次无谓整簇写（写放大 1×），
对"暂时读不到"的簇更是**把证据用 0 覆盖掉**。

由 `AC-30.3` **第 ④ 段**钉住：`AND_REPAIR` 读未写簇 ⇒ ① 错误码原样（`TIMEOUT`）
② `repairs_attempted` 前后相等 ③ `write_calls` 不增、设备轨迹里**没有任何一次写**。
变异体"去掉这道前提"会让这几条断言全红（做法同 `mutate.py`：改副本重编，看判据是否咬）。

### R-13 观测口径：`cluster_reads/cluster_writes` **不是簇数**（2026-11-13）

**出了什么事**：一次排障把它们当成**簇数**去算"写放大倍数"，得出一整套错误结论
（后来按介质级 LBA 归并才发现真实簇数小得多）。查实现才发现**覆盖范围不统一**：

| 路径 | `cluster_reads/writes` 实际行为 | 新计数行为 |
| :--- | :--- | :--- |
| 范围读/写（`stfs_st_read` / `stfs_st_write`） | **按簇** +1 ⇒ 覆盖 N 簇就是 **+N** | 同样 +N |
| 单簇读（`stfs_st_cluster_read`） | +1 | +1 |
| 批量读（`stfs_st_read_clusters`） | `+= n` | `+= n` |
| **单簇写**（`stfs_st_cluster_write`） | **历史上不计数（+0）** | +1 |
| **批量写**（`stfs_st_write_clusters_headed`） | **历史上不计数（+0）** | `+= n` |

⇒ 所以它们**既不能当簇数、也不能当"I/O 调用次数"**。**做任何放大倍数计算请用
`clusters_read_total` / `clusters_written_total`**（`stfs_st_stats_t` **尾部加性追加**，
覆盖所有路径、一律按簇）。口径注释**紧贴字段**写在 `storage.h`（不在远处）。

**判据**（`test_main.c` 的非 AC 用例 "观测口径：cluster_* 是按簇还是按调用"）：
范围写 3 簇 ⇒ `clusters_written_total` **+3**；批量写 3 簇 ⇒ 新计数 **+3** 而旧 `cluster_writes` **+0**
—— 两个计数**在某些路径上给出不同数字**，混用算放大倍数时能立刻看出来。
变异体"把 `clusters_written_total` 改成按调用计（只在第一簇 +1）"⇒ 判据真红（`+1 != +3`）。

### R-14 批量入口必须**按段切分**：簇号线性 ≠ LBA 线性（2026-11-13 根因修复）

**缺陷**（生产路径，`chain_e2e` 第 81 轮暴露）：本层数据区**分两段**（绕开副总账区，见
`stfs_st_geometry_default`），`stfs_st_cluster_lba()` 是**分段映射**；而两个批量入口原来只映射
**首簇**再做**一次线性 IO**（读 `:1689` / 写 `:1820` 的 `n * cluster_sectors`）。跨段那一批：

- 写：第 2..N 簇被写到 `lba(first) + i*cs` —— **那不是它自己的 LBA**（落在**段间 gap**，紧挨副总账区），
  真簇没人写 ⇒ 读回**块头 CRC 不通过**，而接口**返回 OK**（假成功）；
- 读：**返回 OK 却把 gap 里的旧字节静默当数据交给上游**（实测读到 `0x11`，期望 `0xB2`）。

⇒ 两个方向都是**静默数据损坏**，写方向还会**污染段间 gap**（本次实测 n=2 落在 gap 首扇区；
逐字节比较副总账首扇区**未变**；越界长度上界 = `(n-k)*cs`，n ≤ 32 时 ≤ 248 扇区 < gap 的 1031 扇区，
要踩进副账需 n ≥ 130 ⇒ 就我们跑过的参数而言**未触及元数据**，但隔离带确实被写了）。

**修法**：两个批量入口按段切分 —— `run = min(left, 该段剩余簇数)`（`st_seg_run()`），每段各自
`stfs_st_cluster_lba()` + 一次 IO；读侧 `bytes_done` 按已完成簇累计；写侧 `bad_cluster`/`bad_lba`
指向**真正失败那段的起点**（仍是「批量失败不判坏簇」的既有口径）；`st_seg_run()` 返回 0（簇号不在
任何段内）⇒ **拒绝**（fail-closed，**不许静默截断**）。**不动** `stfs_st_cluster_lba()` 语义，也不动 40。

**判据（选点教训）**：`test_main.c` 的「批量读写跨数据段边界」用例固定取 `segment_cluster_base[1] - 1`
作 `first`（段 0 末簇），`n = 2` 必然跨段；写两簇**可区分内容**（头 0x10/0x11、数据 0xA1/0xA2）后
**逐簇读回**校验块头与内容各自正确；读方向先**逐簇**写对再批量读。
**既有 AC-30.11/30.12 的簇号都在同一段内，所以这个缺陷长期是绿的** ⇒ 批量写入的判据**必须专门挑边界簇**。
变异体「让 `st_seg_run()` 永远返回 `left`（退回一次线性 IO）」⇒ 该用例 **4 条断言真红**。

### R-15 位图缓存必须报**事实大小**：`cache_bytes`（2026-11-20，库自证）

**缺陷**（真事故）：缓存槽的跨步是**盘上格式常量** `STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`
（`storage_badsector.c:31` `st_slot_mem()` 按它跨步），而这块内存由**调用方**分配；本层此前只拿到
指针 + 槽数、**收不到字节数** ⇒ 调用方把 `slots × stride` 算成 0 时，30 仍按默认 8 槽跨步 ⇒
**静默越界写**（只会在驱动/堆检测器/verifier 那里暴露 —— 库侧没有任何判据会红）。

**修法（唯一一种说法）**：
1. `stfs_st_context_t` **尾部加性追加** `uint32_t cache_bytes`（既有偏移不变）；
2. `stfs_kernel_st_config_t` 的 **`reserved0` 改名**为 `cache_bytes`（类型/偏移 188/总长 216 B 全不变 ⇒
   既有 `struct_size` 校验零改动），05 适配器加一行 `ctx.cache_bytes = st_cfg->cache_bytes;`；
3. `stfs_st_open()` 在**任何设备 IO 之前**校验：`cache_memory != NULL` 时
   `cache_bytes ≥ slot_count × STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`，否则 `BUFFER_TOO_SMALL`；
   `cache_memory != NULL && cache_bytes == 0` ⇒ **拒绝**（0 **不是**"没给"，老 ctx 清零也必须暴露）；
   `cache_memory == NULL && cache_bytes != 0` ⇒ `INVALID_ARG`（两个矛盾事实）；NO_BITMAP 时本字段不参与。

**判据**（`test_main.c` 的「位图缓存的实际大小契约」，14 项）：① 少 1 字节 ⇒ 拒且**零设备写**；
② `slots=0` + 长度够 8 槽 ⇒ 成功且 `slot_count==8`；③ `slots=0` + 长度 0 ⇒ 拒；
④ `slots=32` ⇒ 成功但 `slot_count` 夹到 8；⑤ 指针错位 4 字节 ⇒ `INVALID_ARG`；
⑥ **用 512×slots 分配**（模拟"表值被改成 512"）⇒ 拒 —— 这就是「表值 == 30 跨步」的强制绑定：
绑定不靠"今天恰好相等"，靠 open 拒绝。

> **注意（跨包影响）**：`cache_bytes == 0` + 非 NULL `cache_memory` 现在**必被拒** ⇒ 所有自有夹具/工具/驱动
> 都必须在开卷前补这个字段（清单见 `STFS-COORD/03` §20）。这是**故意**的成败判据：宁可开卷失败，不要越界写。

### R-16 判据②：顺序请求合并（默认关；2026-12-09）

**缺陷**：字节范围读/写（`stfs_st_read` / `stfs_st_write`）**逐簇**下发设备请求
（`st_read_range` → `st_read_cluster_checked` → `st_load_cluster` → `stfs_st_sector_read`）。
1 MiB = 257 簇 ⇒ **257 次同步往返**；上层若按块来要（40 的旧路径：每块一次 16 B 块头读 +
一次载荷读），就是 **514 次/1 MiB**（判据②那句"≈515 次/MB、每次 ~2 KB"的来源）。

**修法（加法式，默认关）**：
1. `stfs_st_reqmerge_set(int)` 全局开关（`stfs.h` 加性声明；默认 0 = 逐簇旧路径）；
2. 读：整簇对齐的连续段一次 `stfs_st_read_clusters`（窗口 128 KiB → 33 簇/次）。
   暂存用**调用方的目的缓冲**；尾部载荷空间不够时借用 `cluster_scratch` 超出 1 簇的富余；
   两者都不够就退回逐簇。**校验不变**：批量入口逐簇验簇头 CRC32C。
3. 写：整簇连续段把 n 个**已封簇**（`stfs_st_cluster_seal`，唯一实现）拼进
   `cluster_scratch + cluster_size` 那段富余，再一次设备写。只给 1 簇的调用方自动退回逐簇。
4. 失败语义：读批量失败 ⇒ 退回逐簇重放（错误字段与旧路径逐字相同）；
   写批量失败 ⇒ **只回报段首簇、不重放**（写有副作用；与既有批量写入口同口径）。

**读数**（离线 RAM 注入设备，`tools/reqmerge_bench.exe`，1 MiB，cluster 4096 / payload 4088）：

| 场景 | 关（逐簇） | 开（合并） |
| :--- | ---: | ---: |
| `stfs_st_read` 一次读 1 MiB：设备读次数 | **257**（每次 4 KiB） | **8**（≤132 KiB/次） |
| `stfs_st_write` 一次写 1 MiB：设备写次数 | **257**（每次 4 KiB） | **9**（8×128 KiB + 1×4 KiB 尾） |
| 40 旧路径模拟（每块块头+载荷）×1 MiB | **514** | （不受开关影响，见下） |
| 数据 sha256（写前/读回） | 相等 | 相等 |

**开关关掉时逐字不变**（C3）：同一份镜像副本上 `stfs_use getfile` = `reads=22 / 1,139,200 B`，
`putpat 4096` = `writes=20 / 81,920 B / reads=132 / 249,856 B`，改前改后**同一组数字**。

**调用方侧配套（2026-12-09，同批收尾）**：staging 是**调用方内存预算**，本层不擅自分配（INV-2）
⇒ `storage.h` 再加两个**纯宏**（不加符号、不加字段、不动 ABI、不动磁盘布局）：

| 宏 | 含义 |
| :--- | :--- |
| `STFS_ST_REQMERGE_WINDOW_BYTES` | 合并窗口 = **128 KiB**（唯一事实源；`storage.c` 的 `ST_REQMERGE_BYTES` 只是它的短名） |
| `STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(cluster_size)` | 覆盖窗口所需的簇工作区 = `cluster_size × (1 + ceil(窗口 / 载荷))`；4 KiB 簇 ⇒ **34 簇 = 139,264 B**（比"只给 1 簇"多 135,168 B） |

`tools/stfs_use` 已按它给（`--reqmerge on`；关掉时一个字节都不碰 ⇒ 读数逐字不变）。
两个平台驱动**仍是 1 簇**（Windows `stfs_win.c:6848`、Linux `stfs_linux_sb.c:179`）——
驱动侧要的是各自的内存预算 + VM 验证，属**另一单**，本包不越界。

**tools 生产写路径实测（2026-12-09，128 MiB 镜像 / cluster 4096 / `putpat` 1 MiB）**：

| 开关 | 设备写 | 写字节 | 设备读 | 读字节 | 读回 sha256 |
| :--- | ---: | ---: | ---: | ---: | :--- |
| 关（默认） | **52** | 1,124,352 | **103** | 117,760 | 相等 |
| 开 | **28** | 1,124,352 | **103** | 117,760 | 相等 |

其中**数据段** 33 → **9 次**（每次 32 簇 = 128 KiB，每次 ≥64 KiB ✓），其余 19 次是数据之外的写
（4 KiB 的 `putpat` 实测总数 19 ⇒ 非数据写 ≈18，且**不随文件大小增长**）。

⚠ **这 24 次的减少不是本层（30）合并省下来的，必须分清**（2026-12-09 实测）：

| 只开的东西 | putpat 1 MiB 设备写 | 说明 |
| :--- | ---: | :--- |
| 什么都不开 | 52 | 数据 33 次（8 簇/32 KiB）+ 非数据 19 次 |
| **只开 `stfs_st_reqmerge_set(1)`** | **52** | **一次都没变** —— 40 的顺序数据写走 `stfs_st_write_clusters_headed`（自带 staging），**从不调用本层的 `stfs_st_write`** ⇒ 请求合并对 `putpat` 无作用 |
| 只把 40 的批写预算钉到 128 KiB | **28** | 数据 33 → 9；这才是 `putpat` 的批写杠杆（工具入口 `--io-batch-kb`） |

所以："生产写路径吃得到请求合并"这句话按字面要拆成两半 —— **数据段已经在 40 层批过了**（32 KiB/次，
本单把它提到 128 KiB/次），**30 层的合并只对"一次调用跨多簇"的上层有效**。剩下的 19 次是**散点**
（对象/映射/提交），顺序合并不吃它 ⇒ 要再降得走"元数据写合批"，那是另一条线。

#### R-16·a 消费面（2026-12-09 查死；别再按"驱动数据读写的地基"理解）

一条**三环链，缺最后一环**：

| 环 | 事实 | 证据 |
| :--- | :--- | :--- |
| ① 唯一形状正确的消费者 | 40 的**整对象范围写** `cow.c:304`（`stfs_meta_object_write_prepared`：n 簇连续、簇对齐、整载荷长）；K=32 的形态 = **pack 镜像** | `cow.c:287-304`；其注释原文"要再往下压，需要包 30 提供'连续多簇一次设备写'的公开入口"——本开关正是它 |
| ② 驱动与它无关 | 两驱动的数据读写全经 05 → 40；40 的数据面走 `stfs_st_read_clusters` / `stfs_st_write_clusters_headed`（显式批量入口，自带 staging） | `stfs_win.c:18012/18161/18171`（`d->api->file_read/file_write`）；`linux-driver` 无直接 30 调用；`file.c:4975/5133`（批读）、`file.c:2279/6221`（批写） |
| ③ 消费者在生产里**不活** | `pack_scratch` 只在 40 的包内头（`meta.h:1778`），`fs-api-design/stfs.h` **零命中** ⇒ 05 的 `stfs_volume_meta_mem_t` 无此字段 ⇒ **驱动给不出来**（接线口在冻结面；不是性能/正确性否决） | B2 提案 §17.6 登记①（`:721-727`）；`40/小文件合并-设计说明.md:9-11`"Windows 驱动 `grep pack_scratch` = 0 命中 ⇒ 一次都不会触发" |

⇒ 判据：**开关留**，身份是"对象整写的地基"，**不是**驱动数据读写的地基。它今天唯一可复现的收益：

| `--pack on`，4×4000 B 小文件，**收纳那一次关闭** | 设备写 | 写字节 |
| :--- | ---: | ---: |
| 不合并 | 55 | 225,280 |
| `--reqmerge on` | **24** | 225,280 |

⚠ 这是"一次收纳"的单次读数，不是 4 个文件的总量（总量 136 → 74：pack 重写整包的代价仍在，属 40 侧）。
生产（两驱动）**0 收益**，因为它依赖的 pack 在驱动侧恒关。**另外**：pack 自身在真实负载下有 P1 设计
缺陷（逐对收纳 ⇒ 半空包：空间 4.36× / 写 2.45×，见 `docs/PACK-PAIRWISE-2026-12-09.md`）⇒ 在它修好前，
本开关的收益只出现在一个**本身待修**的形态里，仍算纸面收益。

**边界（如实登记）**：
· 读窗口 128 KiB 而不是刚好 64 KiB：4088 B 载荷下 16 簇/次会让 1 MiB 变 17 次（尾 2 簇），
  33 簇/次才是 8 次 —— 每一请求仍 ≥64 KiB；
· 合并路径**没有进包自测**（默认关，`test_main` 仍 1256 项/0 失败）；它的正确性证据是
  `tools/reqmerge_bench` 的多尺寸逐字节 + sha256 对比（1 MiB / 256 KiB / 4 KiB）。

---

## 七、测试覆盖（`test/`）

| 用例 | 覆盖 | 关键断言 |
| :--- | :--- | :--- |
| `AC-30.1` | 簇读写往返 | 5 个簇（含首尾）整簇往返；5 组非对齐跨簇范围；**64 组固定种子的随机偏移/长度**往返；三档簇大小（4096/16384/65536）各一轮；盘上簇头 CRC 用独立助手复算核验 |
| `AC-30.2` | 校验失败上报具体簇号 | 篡改载荷 / 篡改簇头 → `CORRUPT` + `bad_cluster`/`bad_lba`/期望与实际 CRC；跨簇读时 `bytes_done` = 已成功簇的字节数；`VERIFY_NONE` 下只搬簇不解释 |
| `AC-30.3` | 读错误触发写修复（**读侧可选升级**，见 R-12） | 四段：① 修复成功且**恰好一次**写、内容正确；② 修复写失败 → **写类**错误（`DEVICE_WRITE_PROTECTED`，非 `TIMEOUT`/`CORRUPT`）；③ 纯校验模式不升级为写（该簇无数据写）且保守登记坏道；④ **未写簇不修**（2026-11-13 收窄）：`AND_REPAIR` 读未写簇 ⇒ 错误码原样 + `repairs_attempted` 不增 + `write_calls` 不增 + 设备轨迹零写（连位图也不写） |
| `AC-30.4` | 位图损坏可从扫描重建 | 三段：① 清空位图区 → 挂载**不失败** + `bitmap_rebuilt > 0` + 位图为空；② 再清一次后带 `RESCAN_ON_REBUILD` 重开 → 永久坏道由扫描重新推导出来 + `needs_rescan` 归零；③ 造一个"CRC 自洽但版本号是旧版"的头部 → 版本检查判无效后重建，**仍不阻断挂载**（格式升级路径） |
| `AC-30.5` | 分片世代号隔离 | 分片 0~3 各登记一次（世代号 1→2）；只动分片 2 → 该片 2→3、`shards_changed == 1`，其余片世代号与**盘上 1024 B 记录逐字节不变** |
| `AC-30.6` | 紧急保留 | 95% 水位：常规申请 `NO_SPACE` 且设备零写；紧急借用可动保留；保留借空 → `EMERGENCY_RESERVE_CONSUMED`；原地写不受限；越界/自相矛盾的用量回报被拒 |
| `AC-30.7` | S.M.A.R.T. 归一化 | 7 条厂商属性（含重叠语义 187/198 取大、未知 ID 忽略、健康度换算）→ 归一化字段逐项核对；阈值跃迁登记 kind = 10 事件（主体 = `DEFERRED_EVENT`）且**只在跃迁时登记一次**；**L4 `event_append` 对 kind = 10 返回 `FORBIDDEN`**（R-2 实证）；无 S.M.A.R.T. 宿主 → OK + `smart_available == 0` |
| `AC-30.8` | 批量顺序落盘 | 4 条操作（提交顺序刻意与 LBA 顺序不一致）→ 设备侧 LBA 轨迹与提交顺序逐条一致、`commit_seq == 1`；ring：只消费 `COMMITTED`、`ABORTED` 跳过、`WRITING` 停止、`acked_seq` 跳跃到 3、载荷 CRC 不符则**解码器都不被调用**（零设备 I/O） |
| `AC-30.9` | NAND 恒不可用 | `available == 0`、`frozen == 1`、能力位不含 `STFS_CAP_NAND_CACHE`、探测前后设备调用计数不变；**反向半边**：`STFS_CAP_DISCARD` 必须置位（S2 引擎已实现，少报一位同样是假绿） |
| `AC-30.10` | 只读设备写路径 | 三条路径（只读挂载 / 宿主声明写保护 / 设备拒绝写）覆盖：整簇写、范围写、批量写、坏道登记、flush、扫描；只读挂载下读仍正常 |
| `AC-30.11` | 批量簇读 | 一次设备读取 n 簇 + 逐簇 CRC 校验 + 部分成功语义（坏簇只影响自己） |
| `AC-30.12` | 批量簇写 | 一次设备写落 3 簇（簇头/CRC 由本层生成），读回逐字节一致 |
| `AC-30.13` | **写入即修复**（设计稿 §十一.2 第三件套） | 四段正反钉住：① **介质类**写终局失败（TIMEOUT）⇒ 该簇登记进位图（`is_bad_sector` / `cluster_is_bad` 两个外部事实为 1）+ `bad_cluster`/`bad_lba` 如实回报；② **写权限类**失败（`DEVICE_WRITE_PROTECTED`）⇒ **不登记**、也不回报位置；③ **数据类**失败（`CORRUPT`）⇒ **不登记**（设备可写，故"错登记"会真的落盘 ⇒ 判据看盘上位图，不看自报字段）；④ **批量写失败不过判** ⇒ 只回报起始位置、一个簇都不登记，逐簇重试后才精确登记、邻簇不受牵连。三个定向变异各自被抓（见 §7.4） |
| `AC-30.14` | **`bitmap_needs_rescan` 契约**（四处外部判据） | ① 位图区损坏 ⇒ 重建后**盘上头部 `flags` 带 `NEEDS_RESCAN`**（读盘校验，不看内存字段）；② 不扫直接重挂 ⇒ 仍为 1（证明标志来自盘上，非会话残留）；③ 显式跑一整轮 `stfs_st_bad_sector_scan()` ⇒ 返回 OK 且未截断 ⇒ 内存标志清 0 **且盘上头部同步清 0**；④ 再重挂 ⇒ 仍为 0（清除已落盘，不"复活"）。两个定向变异被抓（见 §7.4） |
| `AC-30.15` | **只读挂载发现坏道的可判读性**（B-6 的库侧判据） | 只读挂载 + 该簇读失败 ⇒ ① 错误如实上浮（`TIMEOUT`，不是 OK/CORRUPT）；② **位置可见**：`bad_cluster`/`bad_lba` 指向真正失败的那一簇；③ **登记为零**：`bad_sector_reported == 0` 且 `is_bad_sector()` 仍为 0（"发现了但记不下来"必须可判读，不许静默）。反面对照：同一句判据在**可写**挂载上必须变成 `reported >= 1` 且 `is_bad == 1`（否则本用例等于在测空气） |
| `AC-30.16` | **位图可用性查询**（`stfs_st_bitmap_status()`，加性入口） | `trusted` 与三种"知识缺失"成因一一对应：① 全新卷位图被**重建** ⇒ `needs_rescan=1`、`trusted=0`（"没有已知坏道"不是结论）；② 跑完一整轮扫描 ⇒ `trusted=1`，且**重挂后仍为 1**（已扫事实落盘）；③ 位图区损坏 ⇒ 重建 ⇒ `trusted=0`，再扫 ⇒ 恢复 1；④ `STFS_ST_OPEN_NO_BITMAP` ⇒ `enabled=0`、`trusted=0`；⑤ 只读挂载脏片未持久化被淘汰 ⇒ `evict_unpersisted>0`、`trusted=0`。**双向变异**（恒 1 / 恒 0）各自被抓 |
| `AC-30.17` | **discard 空操作的"零设备 I/O"判据**（S2 取证用例 `test/test_discard_s2.c`，118 项） | `STFS_ST_OPEN_NO_DISCARD` / 设备无能力 / 只读卷 三种降级下，除 `noop_reason` 外**还断言设备总 I/O（读+写）零增量**。为什么必须有这一条：只数 discard 回调（`dcalls == 0`）在"**不发 discard、但偷偷读一次**"的实现上**仍然全绿** ⇒ 那种判据"看起来有、其实没牙"。变异 M-11（在 `st_discard_gate` 里偷读一次）**只被新增的总 I/O 断言抓到**，旧的 `dcalls == 0` 与 `noop_reason` 断言全绿 |
| `AC-30.18` | **坏道上报的降级可见**（`action_status` 不得在错误路径留 OK） | 五段：①只读卷 + `WRITE_TO_REPAIR` ⇒ `rc/action_status` 同为 `READ_ONLY`、`marked==0`、`written_to_repair==0`；②宿主声明写保护 ⇒ 同上同值；③可写卷 + 动作本身失败（范围超簇工作区）⇒ `marked>=1` **且** `written_to_repair==0` **且** `action_status==BUFFER_TOO_SMALL`（"登记了但没修好"三件事同时可见）；④`MIGRATE` 且宿主未装 `event_notify` ⇒ `rc==OK`、`migration_pending==1`、`event_notified==0`、`action_status==NOT_SUPPORTED`；⑤正面对照（可写 + 修复成功 ⇒ `action_status==OK`、`written_to_repair>=1`）。**此前全仓无任何断言读过这个字段** |
| `AC-30.19` | **flush 报真实写入字节**（`bytes_flushed`，加性字段） | 三段：① 有脏分片时 `bytes_flushed == shards_written * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`（**可复算**）且 `shards_written > 0`（先把**非平凡性**钉住 —— 否则"恒 0 的字段"也能过）；② 紧接着再 flush（无脏片）⇒ `shards_written == 0 ∧ bytes_flushed == 0` 且返回码**不是错误**（0 是合法事实，不是"没测"）；③ 写穿路径（`bad_sector_report MARK_ONLY` 自己落盘）之后的 flush 仍报 0（不许把别处写的字节算进本次 flush）。变异"把累加那行注掉"被抓 |
| `AC-30.20` | **写字节分桶的账闭合**（`STFS_DBG_WB_SITES`，票 #3） | 三用例：A 首写失败+快速重试成功；B 首写与重试都失败；C 一次成功。**开关打开** ⇒ ① `sum(分桶 bytes) == ctx->io_write_bytes`（A 8,704 = 2×4,096 基写 + 事件区 512；B 8,192 = 2×4,096；C 4,096）；② 重试成功时包 20 在事件区补写的那 1 扇区**并入触发它的站点**（A 的 8,704 里含这 512 B；B 无补写）；③ 设备侧次数/扇区由**测试设备自数**（A 3 次写/9 扇区、B 2 次/0），与账一致。**开关关闭（默认）** ⇒ 分桶零自增、`io_write_bytes` 只记一次基写（A/B/C 均为 4,096，与改前逐字一致）。证据源：`verify_wbsite.py`（同一源码编 **两档**、各跑 3 次读数一致） |
| 几何与边界 | 几何 + 入参纪律 | 默认几何两段、不越界不重叠、位图贴尾、最小分区可推导；非法分区/簇大小/入参被拒；过期句柄 `INVALID_HANDLE`；统计可观测 |
| 位图跨多分片 | 缓存淘汰路径（R-8 的回归防线） | 一次登记跨 10 片而缓存仅 8 槽：每片都被持久化、盘上记录 CRC/`bad_count` 自洽、世代号只在被触及的片上 +1；未触及分片世代号仍为 1 |
| 淘汰脏片写权限边界 | 缓存淘汰 × 写权限（R-9 的回归防线） | 双向：**只读**挂载 + 盘上位图无效 ⇒ 第 `slot_count+1` 片装载仍 `STFS_OK/bad=0`、`bitmap_evict_unpersisted > 0`、`bitmap_persists == 0`、`needs_rescan != 0`、簇级查询可用；**可写**挂载 + 介质写超时（非写权限类）⇒ 同一淘汰路径把 `STFS_ERR_TIMEOUT` 原样抛出、计数不增长、`write_protected` 未粘住 |

> **AC-30.13 的语义旁注（比断言更该被记住的一条）**：批量写（`stfs_st_write_clusters_headed`）
> 失败时**一个簇都不登记为坏** —— 本层无从知道 n 个簇里是哪一簇写不动，把 n 个簇一起判坏会
> **永久吃掉容量**。它只如实回报起始 `bad_cluster`/`bad_lba`，由调用方（包 70）逐簇重试；
> 逐簇重试才会走单簇路径并**精确**登记。反过来，**权限类 / 数据类**写失败也一律不登记
> （介质写不动 ≠ 介质坏；数据问题 ≠ 介质定位问题），这条闸门由 `st_note_write_failure()` 单一实现点持有。
>
> 测试用**自建错误注入设备**（`test/test_device.c`）：RAM 镜像 + 坏道列表（永久读失败，供重扫发现）
> + 失败模式（超时/写保护/一般错误）+ LBA 轨迹 + S.M.A.R.T. 桩 + 事件回调计数。
> 为什么不复用包 20 的测试设备：那是 20 包的冻结交付面，且本包需要的注入面不同（坏道编号与轨迹）。

### 诊断开关：`STFS_DBG_WB_SITES`（写字节分桶，默认关）

| 项 | 内容 |
| :--- | :--- |
| 位置 | `storage.c` 的写核心 `st_sector_write_core()`；§15 的 `stfs_st_sector_write_site` 只是它的薄包装（无站点入口 `stfs_st_sector_write` 已于 2026-12-09 删除：9 条调用点全部改走带站点入口，它全仓 0 调用） |
| 默认 | **不定义**（生产构建零自增、零分支） |
| 打开 | `-DSTFS_DBG_WB_SITES`（与 `STFS_DBG_IO_BANDS` 同族；工具侧用 `tools/build_stfs_use.py --define`） |
| 口径 | 记**设备实际收到的写**：基写 count 扇区；首写失败 ⇒ 包 20 的快速重试又发一次同样的 count（再记 count）；重试成功 ⇒ 包 20 在事件区补写 1 扇区（并入**触发它的站点**）。于是 `sum(分桶 bytes) == io_write_bytes` |
| 关掉 | 写语义/返回值/重试策略一字不动；`io_write_bytes` 与改前**逐字节一致**（一次调用只记一次）；分桶零自增 |
| 回退 | 不定义该宏即回退；无运行时开关、无状态残留 |
| 证据 | `python 30-存储抽象层/verify_wbsite.py`（同一源码编 OFF/ON 两档、各跑 3 次、读数一致） |

> **为什么不做第 9 个独立站点**：读取方 `tools/stfs_use.c` 已经 `#include "storage.h"`（:73）又自己写死
> `extern ...[8]`（:2452），所以「加第 9 站点」不是**静默漏账**而是 **tools 编译期报红**（实测：
> `redeclaration ... 'unsigned long long[8]' vs 'unsigned long long[9]'`）。扩数组必须与 tools 同一提交改
> （票 #2 的前置），故本层把事件区那 1 扇区并入**触发它的站点**，账仍闭合、判据不受影响。
>
> 分桶数组**无条件定义**（默认构建恒 0）：读取方在默认构建下也 `extern` 读它，随宏一起消失会让默认构建链接失败；
> 关掉时只是**不再自增**，因此生产写路径不付那两次 64 位自增。

### 测试强度：变异测试（自查，不是"跑绿就算"）

用例通过只说明"没红"，不说明"能红"。故对本包实现注入了 **11 处**定向缺陷，逐条确认由**对应的 AC**
抓到（11/11，未被抓到的为 0）：

| 注入的缺陷 | 应由哪条 AC 抓到 |
| :--- | :--- |
| 簇头校验恒返回"通过" | `AC-30.2` |
| 终局写错误映射成读类错误（`TIMEOUT`） | `AC-30.3` |
| 只读闸门被短路 | `AC-30.10` |
| NAND 探测改报"可用" | `AC-30.9` |
| 批量按逆序执行 | `AC-30.8` |
| 紧急保留闸门放行常规申请 | `AC-30.6` |
| 变更时递增**错误分片**的世代号 | `AC-30.5` |
| 位图损坏时改为让挂载失败 | `AC-30.4` |
| **去掉位图格式版本检查**（旧镜像被当成本代采信） | `AC-30.4` |
| 归一化字段张冠李戴（重映射 ↔ 待处理） | `AC-30.7` |
| 簇头 CRC 写入时被破坏 | `AC-30.1` |

> 这轮自查还靠**新增**的"一次登记跨 10 片、缓存仅 8 槽"用例抓到一个真实缺陷（R-8）：
> 4 片以内的登记不触发缓存淘汰，所以 AC-30.4/30.5 都看不见它。
>
> R-9 的收口另做了一轮**双向**变异（把"仅无写权限时容错"的快照分别换成常量 `1` / `0`）：
> 恒真 → 反面控制红（`STFS_ERR_TIMEOUT` 被吞掉、计数被误记）；恒假 → 正向红（只读下查询又
> 变成"查不到"）。两次都只红在目标断言上，还原后 `sha256` 与改动前逐字节相同、**989/0 全绿**。
> 原始输出见 [`FREEZE.md`](FREEZE.md) §7.4。

---

## 八、边界与不做的事（避免各自解释）

- ❌ **不做分配**：空闲空间与 extent 归包 70；本层只提供"分配前水位闸门"与位图**读**接口。
- ❌ **不做卷级布局权威**：几何由调用方给出；`stfs_st_geometry_default()` 只是引导默认。
- ❌ **不解析簇内容**（`INV-4`）：只搬簇、算/验头部 CRC32C，绝不解释载荷语义。
- ❌ **不解析 ring 载荷**：opcode 表属 L3；本层只做提交顺序、可见性（`COMMITTED`）、CRC 与确认。
- ❌ **不做 S.M.A.R.T. 的平台调用**：ATA PASS THROUGH / SG_IO 属宿主胶水（与包 20 平台包装同一分工）。
- ⛔ **混合加速（NAND 缓存 / SLC 缓存）：禁止**（人类裁定 2026-11-11，"做了要出事"）。本层只留恒"不可用"的
  探测点（AC-30.9），不暴露 `STFS_CAP_NAND_CACHE`、不产生任何 NAND 相关调用。**解冻前提不存在**——
  不是"等一期做完再开"，别把它当二期计划读。
- ✅ **SSD 本体及其优化（S2 / discard / TRIM）在范围内**（"优化后可用"）：未接 = 做了但没接上 ⇒ **必须修**
  （优化项优先级，不是主线，但**不是**可排除项）。注意区分第三档：SSD 优化层里的**语义化放置**已被上级
  明确排除（`10-公共约定` §17 铁则），不属本条。
- **不做策略**：是否修复（`STFS_VERIFY_*` 三档）、是否迁移（`stfs_bad_sector_action_t`）、
  恶化阈值（`stfs_st_smart_policy_t`）全部由**调用方**选择，本层只执行并如实回报。
- **未定义项不发明**（`10-公共约定` §10）：并发模型与锁粒度、崩溃一致性分级保证、
  配额 / send-recv / SMB 锁语义。本层按"单线程无锁"这一安全默认实现。

## 消费面声明（2026-12-14）

本包导出一大组**包内内部面**：位图/CRC/坏道/端序的实现面。它们在 30 内部与 40/50 有调用点，
但**不对驱动/tools 承诺**（驱动走 stfs_kernel_v1_t 的 44 个内核子表成员）：

stfs_st_read_clusters、stfs_st_cluster_write_headed、stfs_st_cluster_init、stfs_st_batch_run_and_discard、
stfs_st_is_bad_sector、stfs_st_shard_info、stfs_st_shard_subject、stfs_st_bad_sector_scan、
stfs_st_bitmap_status、stfs_st_space_check、stfs_st_device_health、stfs_st_impl_caps、
stfs_st_host_is_little_endian、stfs_st_read_u32le、stfs_st_write_u32le、stfs_st_cluster_crc、
stfs_st_cluster_seal、stfs_st_cluster_verify、stfs_st_bitmap_header_crc、stfs_st_bitmap_shard_crc、
stfs_st_sector_write_site、stfs_st_notify_event、stfs_st_bitmap_open、stfs_st_bitmap_sync_header、
stfs_st_bitmap_flush、stfs_st_bitmap_mark、stfs_st_bitmap_rescan（b）。

**仅供测试/运维（c）**：stfs_st_discard_capable、stfs_st_smart_normalize、stfs_st_nand_cache_probe、stfs_st_stats。

分类与每条依据：docs/API-CONSUMER-CLASSIFICATION-2026-12-14.md §4；台账：verify/api-consumer-baseline.txt。
---

## R-17 · 提交窗口写合并（★task-127，判据② 第二半；默认关）

**开关**：`stfs_st_write_window_set(int)`（本包全局，默认 0）。关时一条指令都不执行。

```c
stfs_status_t stfs_st_write_window_begin(stfs_handle_t h);      /* 幂等；嵌套只加深度 */
stfs_status_t stfs_st_write_window_end(stfs_handle_t h, uint32_t *gap, uint32_t *quick);
int           stfs_st_write_window_active(stfs_handle_t h);    /* 1 = 写真的会被缓冲 */
```

**它做什么**：窗口内**整簇**的写不立即下发，而是按 **LBA 升序**攒进调用方簇工作区里超出 1 簇的
那段 staging（与 `--reqmerge` 同一块内存：**不新增分配、不改结构体、不改 ABI**）；关窗时把
**相邻簇拼成一次设备写**。缓冲里保持有序 ⇒ flush 不需要第二块缓冲。

**不要求 `lba % cluster_sectors == 0`**：簇→LBA 的基址本身带偏移（实测数据区首簇 = 67489 = 8×8436+1），
要求"簇号对齐"会把所有真实写挡在门外（第一版就是这么错的：`rej[unaligned]=14`）。合并只需要
"相邻簇的 LBA 也相邻"，这个由 flush 时按差值逐条验证。

**闸门（每条都有分桶计数 `g_stfs_st_wcwin_rej[]`，"窗口开了却没合并"时可判读是被哪条挡住的）**：

| 条件 | 处置 | 理由 |
| :--- | :--- | :--- |
| staging = 0（调用方只给 1 簇） | 不缓冲 | 今天的两个驱动就是这一档 ⇒ `begin` 返回 OK 但不生效 |
| `count != cluster_sectors` | 先 flush 再直写 | 部分簇写要先整簇读回（RMW），不能延后 |
| 源缓冲落在 staging 里 | 先 flush 再直写 | 否则 memcpy 自我重叠 |
| 同一簇在本窗口内被写第二次 | **就地覆盖**（后写覆盖先写） | 窗口内两次写之间没有读（有读就先 flush）⇒ 只有最后一版会被提交点指向 |
| 窗口满（默认 33 槽） | 先 flush 再直写 | — |
| 任何读（`stfs_st_sector_read`）、任何 `stfs_st_flush`、`stfs_st_close` | **先排空窗口** | 见下 |

**顺序与崩溃一致性**：被缓冲的只有"提交点之前无人引用"的写（阶段 C 的新对象、新数据簇/块头）；
屏障与读者都会先触发排空 ⇒ 凡被提交点指向的内容都在屏障之前进设备。提交点本身是 512 B 扇区写
（非整簇）⇒ 它一定先排空窗口，**不会**被缓冲。

**唯一的行为差异**：缓冲中的写对调用方**先返回成功**，真失败在关窗/flush 时暴露，由调用方按
"阶段 C 失败"处理（本次提交作废、不落日志、不落提交点）。合并段的 `integrity_gap`/`quick_retry`
汇总到 `end` 的出参。

**读数**（宿主文件镜像，`tools/stfs_use`，完整取证见 `docs/STATE-2026-12-16.md`）：

```
putpat 1 MiB：写 28 → 15（目标 ≤16）；4 KiB：19 → 5；写字节/读次数/读字节/读回 sha 逐字不变
变异体（--define STFS_ABLATE_WCWIN：窗口收下但恒不缓冲）⇒ 28 / 19（判据红）
```

**今天的消费面**：40 的 `stfs_meta_edit_commit`（内层，C 阶段）与 `stfs_meta_file_write`（外层，整笔写）；
驱动侧已接线 —— Windows 驱动用 `Parameters\WcWin`（默认 0）在挂载期解一次，并把库里的自证计数接成诊断键
`WcBuffered/WcFlushed/WcMergedRuns/WcBegin*/WcRej*`（见 `windows-driver/README.md`）。
**staging 已就位**：驱动按 `STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE` 给足（4 KiB 簇 ⇒ 139,264 B = 0x22000），
并落 `ScratchStaging=1`；`0x21000` 是修这个下界之前的旧值（旧值每档少 1 簇 ⇒ 合并静默不生效）。


---

## R-18 · Step D0：可重入簇写/读（调用方私有 scratch；W1B Step D 前置，2026-12-31）

**为什么**：W1B D1 要把 40 `file_write` 拆成「短锁 prepare_begin → 无锁 prepare_data → 短锁 commit」。
旧 `stfs_st_cluster_write_headed` 把整簇镜像拼在共享 `ctx->cluster_scratch`，并读写共享
`ctx->unwritten[]` / 写窗口 / `ctx->stats` / 全局诊断计数 / 坏道位图 —— 多线程同时 prepare_data 会互相踩。
本批新增一组只依赖「调用方私有 scratch + 挂载期只读字段 + safepath 设备回调」的等价写/读入口；
旧入口一行未改，默认路径读数逐字不变。

```c
#define STFS_ST_REENT_HEADED_FRESH    1u  /* 新/预留簇：未覆盖部分 = 逻辑零，零读盘 */
#define STFS_ST_REENT_HEADED_EXISTING 2u  /* 已写簇：读入 scratch 验 CRC 后 RMW；坏内容 => CORRUPT */
stfs_status_t stfs_st_cluster_write_headed_ex(stfs_handle_t handle, stfs_cluster_t cluster,
                                              uint8_t *scratch, uint32_t scratch_bytes,
                                              const uint8_t *head, uint32_t head_len,
                                              const uint8_t *data, uint32_t data_len,
                                              uint32_t purpose, uint32_t mode,
                                              stfs_st_io_result_t *out);
stfs_status_t stfs_st_cluster_read_ex(stfs_handle_t handle, stfs_cluster_t cluster,
                                      uint8_t *scratch, uint32_t scratch_bytes,
                                      uint8_t *buf, uint32_t buf_len, uint32_t verify,
                                      stfs_st_io_result_t *out);
stfs_status_t stfs_st_unwritten_consume_range(stfs_handle_t handle, stfs_cluster_t first,
                                              uint32_t count);
```

**契约（逐条被 `test/test_reentrant.c` 钉住）**：

- 写/读只用调用方 `scratch`（`scratch_bytes >= cluster_size`）；不读写 `ctx->cluster_scratch`；
- 不读写 `ctx->unwritten[]`：新/预留簇由调用方显式给 `FRESH`（未覆盖部分按逻辑零，不读盘），
  已写簇给 `EXISTING`（先读入 scratch 验 CRC 后 RMW；老内容非零且 CRC 不符 ⇒ `CORRUPT`，全零簇可写）；
- 不进/不依赖写窗口（`g_st_wc*`）：直接经 safepath 下发设备写，不缓冲、不合并；
- 不写 `ctx->stats`、全局诊断数组/计数、坏道位图（不调用 `st_note_bad` / `st_note_write_failure`），
  也不改 `ctx->write_protected`；
- 写失败/读失败按旧口径填 `out`（`bad_cluster` / `bad_lba` / `crc_expected` / `crc_actual`），
  但不登记坏道；预留簇的归还/回退由调用方（40）负责；
- 写仍遵守 20 包两段式失败模型（首写失败快速重试一次；`quick_retry_succeeded` ⇒ 写已生效、不得重发；
  `supplement_registered==0` ⇒ `integrity_gap=1`），`quick_retry`/`gap` 回填 `out`；
- 读只支持 `STFS_VERIFY_NONE` / `STFS_VERIFY_CRC32C`（`AND_REPAIR` 需要写修复/登记 ⇒ `INVALID_ARG`）；
- 并发：同卷多线程可同时调用（各自 scratch + 宿主设备回调可并发）；
- `stfs_st_unwritten_consume_range` 例外：它修改共享 unwritten 表，须在既有串行化（40 `lib_lock`）内调用，
  仅 commit/abort 清理预留簇标记用（内部消费后合并压缩空洞项）。

**验证**：`python 30-存储抽象层/build.py` ⇒ **2091 项 / 0 失败**（基线 1929 + D0 162）；
其中 4 线程 × 64 次并发的 FRESH 与 EXISTING RMW 逐簇校验内容，设备写/读次数精确、
共享 scratch / stats / unwritten / 写窗口 / 全局诊断计数全程不变；介质类写失败只发首写 + 一次快速重试、
不产生位图/修复写，失败后复用同簇 FRESH 重写无残留、旧数据簇逐字节不变、重挂载后旧/新簇可读。
