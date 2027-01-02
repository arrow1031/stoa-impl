# 20 · 兼容层与安全路径 — 实现说明

> 本文件是**代码层**说明（怎么实现的、为什么这么实现）。
> 规范层看 meta 仓的 [`开发包.md`](https://github.com/arrow1031/stoa/blob/main/StFS开发包/20-兼容层与安全路径/开发包.md)；
> 全局约束看 [`10-公共约定`](https://github.com/arrow1031/stoa/blob/main/StFS开发包/10-公共约定.md)；
> 对外 C ABI 看本仓子模块的 [`stfs.h`](../fs-api-design/stfs.h)。
>
> **状态**：`AC-20.1` ~ `AC-20.13` 全部通过（测试 **340 项**检查，0 失败；其中 **65 项**来自
> S2 加性扩展「卷定位——按分区起始偏移打开」，见 §二.1）。
> **已冻结**：冻结基准、验证证据与变更策略见 [`FREEZE.md`](FREEZE.md)。
> **API 版本要求**：`stfs.h` **v1.1.0+（ABI 1.2）** —— 本包引用其上收的 `STFS_LEDGER_MAGIC`，
> 并**上报** v1.1.0 尾部追加的副本地址三字段（`secondary_lba` / `boot_table_lba` /
> `boot_table_backup_lba`）；头文件过旧会在**预处理期**显式报错（两处守卫见 R-6 与 R-14），
> 不会静默降级。

---

## 一、怎么构建与验证

```bash
# 依赖：Python 3.8+ 与 zig（ZIG 环境变量 / PATH / <仓库根>/.tools/ziglang/）
# 需要 stfs.h：初始化 fs-api-design 子模块（git submodule update --init）
python build.py               # 构建 + 跑测试 + 静态检查
python build.py --clean       # 先清 build/ 再构建
python build.py --skip-tests  # 只编译与静态检查
```

> 为什么构建脚本是 Python 而不是 PowerShell：Windows PowerShell 5.1 会把**无 BOM 的
> UTF-8 脚本按 ANSI 解析**（中文注释/消息会解析出错，必须带 BOM 才安全）；Python
> 源码默认 UTF-8，同一份脚本在 Windows 与 Linux CI 上行为一致，且与本项目 API 仓的
> `verify/*.py` 工具风格统一。

`build.py` 的六个阶段（任一失败即非零退出）：

| 阶段 | 内容 | 对应验收 |
| :--- | :--- | :--- |
| 1 | 4 个实现文件主机编译（C11 `-Wall -Wextra -Werror`） | 编码规范（`10` §9） |
| 2 | 链接测试可执行文件 | — |
| 3 | 运行 `test/test_main.c`（**340 项检查**，含 S2 加性的「卷定位」65 项与 B9 设备绑定闸门 17 项） | `AC-20.1`~`20.9`、`AC-20.13` |
| 4 | UEFI freestanding 编译（`-target x86_64-uefi`）+ **对侧平台交叉链接**（Windows 主机交叉链 Linux 版测试二进制，反之亦然） | 可链接进 B0 的 `.efi`；POSIX/Windows 两侧均可编译 |
| 5 | 目标文件符号串扫描 + 实现源码扫描 | `AC-20.10` / `AC-20.11` |
| 6 | 头文件 C11 与 C++17 双编译 | `AC-20.12` |
| 7 | **写落介质判据**（`test/write_durability.c`，Windows 才跑）：同一写块的单笔 / 批量 / 开关回退 | 本单新增，见 R-16 |

> 脚本把 zig 的缓存与临时目录重定向到包内 `build/`（受限环境下 `%LOCALAPPDATA%`
> 可能不可写）。`build/` 全是**可再生**产物，可随时删除（`--clean` 即重新生成）。
> 阶段 4 的对侧交叉链接**已实际抓到两个真实缺陷**：严格 C11 下 glibc 不暴露
> `clock_gettime`（需 `_POSIX_C_SOURCE`）、`usleep` 在该宏下不可见（已换 `nanosleep`）。
> 同类问题若只在本机 Windows 上构建是发现不了的。

---

## 二、文件清单（交付物映射）

| 文件 | 开发包要求的交付物 | 说明 |
| :--- | :--- | :--- |
| [`safepath.c`](safepath.c) | `safepath.c` | 七个入口 + 错误处理；唯一例外 `event_append` 也在此 |
| [`safepath_crc32c.c`](safepath_crc32c.c) | `safepath_crc32c.c` | CRC32C：SSE4.2 硬件指令（运行期探测）+ 表驱动回退 |
| [`safepath_platform_user.c`](safepath_platform_user.c) | `safepath_platform_user.c` | Windows（`Overlapped`+`CancelIoEx`）/ POSIX（`pread`+`poll`） |
| [`safepath_platform_uefi.c`](safepath_platform_uefi.c) | `safepath_platform_uefi.c` | `EFI_BLOCK_IO_PROTOCOL` 包装，零 EDK2 依赖 |
| [`test/`](test/) | `test/` | 错误注入设备 + 卷构建器 + AC 测试 + 假 EFI 后端 + 真实文件端到端 |
| [`safepath.h`](safepath.h) | （新增） | 设备描述符、平台胶水 API、包内公共函数 |
| [`stfs_disk_layout.h`](stfs_disk_layout.h) | （新增） | **磁盘格式 v2 冻结提案**：总账 / 引导表 / 事件记录布局 |
| [`safepath_uefi_types.h`](safepath_uefi_types.h) | （新增） | 最小 EFI 类型（UEFI 包装与测试共用）。**偏移断言的字面量取自 UEFI 规范**；`BlockIoMedia.LastBlock` 是 `EFI_LBA`＝`u64`（偏移 24）——该字段曾被写成 `u32`@20，由 L2 真固件冒烟揪出，见文件头修订说明 |
| [`build.py`](build.py) | （新增） | 构建 / 测试 / 静态检查一体脚本（Python 3，跨平台） |
| [`verify_freeze.py`](verify_freeze.py) | （新增） | 冻结前机械核验：格式常量 vs 文档、尺寸断言、AC 矩阵、陈旧引用、指针一致性 |
| [`FREEZE.md`](FREEZE.md) | （新增） | **冻结记录**：冻结基准、验证证据、已知边界、冻结后变更策略 |

### 二.1 加性扩展（S2 第一步）：卷定位——按分区起始偏移打开

> 取向：**驱动认领 / 原生可管理**（`10-公共约定.md` §16.3）。本扩展**纯加性**——既有七个入口与
> 既有判据**零改动**；冻结留痕见 `FREEZE.md` **§0.1**。它是 `AC-D0.25`（镜像级端到端）的前置。

| 新增入口 | 语义（四条硬约束） |
| :--- | :--- |
| `stfs_sp_placement_t` | 卷定位三元组：**设备自述**块大小 / 起始字节偏移 / 簇大小（`struct_size` 机制 ⇒ 加性） |
| `stfs_sp_placement_check()` | ① 换算取**设备自述**块大小（**任何地方不许假设 512**）；② 对齐须**设备块与簇同时满足**，不满足即 `STFS_ERR_INVALID_ARG`、**绝不自动取整**，且**零读** |
| `stfs_sp_offset_attach()` / `stfs_sp_offset_detach()` | ③ 容量**收缩为卷容量**；④ 卷内越界**一发都不发到底层**（否则会读到相邻分区/分区表）。**契约：`inner` 由调用方持有**——本层既不持有也不释放（存储必须比包装活得久） |

**真固件证据（QEMU + OVMF；`verify/vm_smoke.py` 290 项 / 0 失败）**：同一份镜像挂成 **512 与 4096**
两种真设备都能按偏移打开（`offset_attach rc=0`、`30 open rc=0`、`cluster_count=23878`、`40 ledger rc=0`）；
两种设备读出的**卷级事实逐项相同**（`same_512_vs_4096=1`），并与**固件自己的分区子句柄**
（独立于我们的偏移算术）**两条路同义**（`fw child same=1`）；负对照全红：偏移 `+1` / `+512` / `+2048`
都报 `STFS_ERR_INVALID_ARG(-20)` 且 **reads=0**，错位置读总账 `rc=101`（**判据有牙**）。

---

## 三、磁盘格式 v2（固定偏移 + 固定结构体）

LBA 单位 = 512 B 扇区，**相对分区起始**（宿主把 `ctx.device` 绑定到分区设备；
安全路径不做设备发现）。**小端**；运行期检查宿主端序，大端返回
`STFS_ERR_NOT_SUPPORTED`，绝不静默错读。

| 区段 | 起始 LBA | 大小 | 说明 |
| :--- | ---: | :--- | :--- |
| 兼容区 | 0 | 65536 扇区（32 MiB） | 仅传统 BIOS 引导与引导配置；安全路径不读 |
| **主总账** | 65536 | 512 扇区（256 KiB） | 结构体在区首扇区，其余留作尾部追加 |
| 引导文件表（主） | 66048 | 1 扇区 | 紧跟主总账区 |
| 事件区（主） | 66049 | 256 扇区 = 256 条记录 | 一条记录独占一扇区 |
| 紧急借用区 | 66305 | 64 扇区 = 64 条记录 | `INV-8`：事件区满时借用，常规写入不占 |
| **副总账** | `(总扇区/2) & ~1023` | 512 扇区 | 分区中部，由**设备容量推导**（主总账坏时也能定位） |
| 引导文件表（副） | 副总账 + 512 | 1 扇区 | 主表坏时降级读取 |

**取值理由**：主总账位置固定 ⇒ 解析不依赖任何配置读取（关键设计点 3：引导路径
零恢复依赖）；副总账用**容量推导**而非主总账里的字段，因为"主总账已损坏"正是
需要它的场合；分区最小容量 `STFS_LAYOUT_MIN_PARTITION_SECTORS` = 136832 扇区
（≈66.8 MiB），保证主/副区不重叠且留 512 KiB 隔离带。

| 结构 | 大小 | CRC32C 覆盖 | 关键点 |
| :--- | ---: | :--- | :--- |
| `stfs_disk_ledger_t` | 104 B | `[0, 100)` | `magic` / `version` / `cluster_size` / `boot_entry_count` / `txn_id` / **四个簇号（B7：其中三个宽化到 u64，`crossfile_clusters` 是簇数、保持 u32）** / 日志量 / 副总账与引导表 LBA。88 → 104 见下方 B7 说明 |
| `stfs_disk_boot_table_t` | 120 B | `[0, 116)` | 魔数用 `stfs.h` 的 `STFS_BOOT_TABLE_MAGIC`；固定 4 条条目 |
| `stfs_disk_event_record_t` | 64 B | `[0, 60)` | `kind`(0=空槽) + `subject`(40) + `offset`(u64) + `length`(u32) + CRC |

`stfs_disk_layout.h` 里对 **sizeof 与每个字段偏移**都下了编译期断言
（`STFS_STATIC_ASSERT`）：任何布局漂移在编译期失败，而不是运行期静默错位。
`magic` 值本身也锚定在断言里（`STFS_LEDGER_MAGIC == 0x3147444C53465453`）。

> 包 `40` 要求"总账字段偏移与大小一经冻结不可改"——本文件即该冻结的落地物，
> `30`/`40`/`50`/`B0` 必须 include 本文件引用常量，不得自建副本。

### B7：地址宽度 u32→u64（**有意破例，旧卷不再保证可读**）

`stfs_disk_ledger_t` 的三个簇号字段（`checkpoint_cluster` / `root_log_cluster` /
`crossfile_start_cluster`）由 `uint32_t` 宽化为 `stfs_cluster_t`（= 64 位）：
32 位簇号是 **4 KiB 簇下 16 TiB** 的硬天花板。结构 **88 → 104 字节**，
CRC 覆盖面 `[0,84)` → `[0,100)`；`crossfile_clusters`（**簇数**）与
`cluster_size` / `boot_entry_count` 不随地址位宽变，保持 u32。

- 上一条"字段偏移与大小不可改"的约束**本批有意破例**：按 §H 的单一版本策略执行，
  **不保留旧宽度读路径**；此处不再声称"不可改"，以免留下假话。
- **旧格式不存在**（人类裁定，2026-10-25）：本格式**从未发布**过 88 B 版本，
  因此不存在"旧卷"这回事，也**不保留任何旧宽度判别路径**。读到 88 B 形态的字节时，
  按既有的魔数 / CRC32C / 版本自洽判定处理 ⇒ 结果是 `STFS_ERR_CORRUPT`
  （那本来就不是本格式的合法记录）。这与 `safepath.c` 的口令注释一致：
  **单一格式、无兼容层**，不得为"旧宽度"加 `NOT_SUPPORTED` 之类的分支。
- **本批未抬 `STFS_DISK_FORMAT_VERSION`**（这属"磁盘格式 v2"，按本包 FREEZE §5
  是"须先裁定"的解冻项）。是否随宽度撞版本号见交接报告的裁定项 **R1**。
- ★**后续已抬到 2**（2026-12-02，提交 `c15dd8c`）：v2 超级块 `struct_size = 128`、
  `version = 2`、head CRC32C 覆盖 `[0,32)` / tail CRC32C 覆盖 `[40,struct_size)`、
  `feature_set_size = 32`、`[128,512)` 必须全 0。抬版本的动因是**特性位原先不在任何 CRC 覆盖内**
  （v1 只覆盖 `[0,32)`）⇒ 破损的特性位会被静默接受；常量见 `stfs_disk_layout.h:54,88..91`，
  判据见 `D0-卷与分区管理/d0_selfdesc.c`。B7 的"旧 88 B 字节 ⇒ `CORRUPT`"结论不受影响
  （v1 的 36 B 头现在由 `struct_size` 判据直接拒掉）。

---

## 四、实现决策记录

### R-1 扇区写两段式返回值（与 API v1.0.1 逐条一致）

`stfs.h` v1.0.0 的注释"快速重试成功 → 返回 `STFS_OK`"与 `AC-20.3` 冲突
（那样 `STFS_ERR_SAFEPATH_QUICK_RETRY_DONE` 永不可观测、异常被 `rc < 0` 检查掩盖）。
本包按 AC 实现为返回 `-130`，并已在 **API v1.0.1 适配报告**中确认规格已向实现对齐。
当前语义：

| 场景 | 返回 | out 标志 |
| :--- | :--- | :--- |
| 首次成功 | `STFS_OK` | `quick_retry_done = 0` |
| 首次失败，重试成功，事件已登记 | `STFS_ERR_SAFEPATH_QUICK_RETRY_DONE` | `done=1, succeeded=1, registered=1` |
| 首次失败，重试成功，事件登记失败 | `SAFEPATH_EVENT_LOG_EXHAUSTED` / `SAFEPATH_APPEND_UNCERTAIN` | `done=1, succeeded=1, registered=0` |
| 两次均失败 | 终局写错误（`TIMEOUT` / `INTEGRITY_UNCERTAIN` / `DEVICE_WRITE_PROTECTED` / `CORRUPT` 等） | `done=1, succeeded=0` |

**写是否生效，看 `quick_retry_succeeded`，不要只看 `quick_retry_done`**（v1.0.1 措辞）：

- `quick_retry_succeeded = 1` → 写已生效，**不得重发同一写请求**（防双写铁律）；
- `quick_retry_succeeded = 0` → 两次均失败，**写未生效，此情形允许重发**（唯一例外）。

**防双写铁律**：除"两次均失败"（写未生效，允许重发）外，写已生效——调用方在
**任何**非 `STFS_OK` 返回下都**不得重发同一写请求**（重发会造成双写）。收到
`QUICK_RETRY_DONE` 后应当做的事是排空高优先事件，而不是重写。
`succeeded = 1` 而 `supplement_registered = 0` 表示存在**未登记的完整性缺口**。

**上表第 3 行（重试成功但事件登记失败）的机器判据**（2026-11-11 补）：
`test_main.c` 的 `AC-20.4 补` 用例先把主事件区 + 借用区填满 320 条，再让数据写"首失败、重试成功"
⇒ 断言返回的是**登记错误**（`SAFEPATH_EVENT_LOG_EXHAUSTED`，**不是** `QUICK_RETRY_DONE`）、
`quick_retry_succeeded == 1`、盘上数据正确、而 `supplement_registered == 0`。
两条定向变异由 `mutate.py` 持有（**判据不同，不要合并**）：
① 通道未接（`event_append` 不调）⇒ 盘上取不到事件、`supplement_registered` 回 0；
② 登记失败却置 1（谎报）⇒ 只有这条补充用例抓得到。

`sector_write` 的 `out` 在**任何**返回值下都有效（规格为此加了全局约定的例外；
错误路径承载事实链：试了几次、成功没有、补充登记了没有）。

### R-2 事件记录映射契约（含 `occurred_ns` 不落盘）

`stfs_safe_event_append_options_t`（72 B）→ 盘上 64 B 记录的映射：

| options 字段 | 落盘 | 说明 |
| :--- | :--- | :--- |
| `kind` | ✅ | 0 = 空槽；占用记录必须 `kind != 0` 且 CRC 通过 |
| `subject` | ✅ | 40 B 原样 |
| `offset` | ✅ | u64 字节偏移 |
| `length` | ✅ | **收窄为 u32**；> `0xFFFFFFFF` 返回 `STFS_ERR_INVALID_ARG`，更大范围用 `subject.a/b` 表达 |
| `occurred_ns` | ❌ | **不落盘**（记录容量被 `STFS_SAFEPATH_EVENT_SIZE`=64 钉死）；排空时由上层重新计时 |

**一条记录独占一个 512 B 扇区**：追加 = 单扇区写，撕裂半径只有本条记录——若按
64 B 胶囊打包，一次读改写可能同时破坏同扇区里已提交的旧记录。CRC 覆盖
`[0, 60)`，**包含 `[4,8)` 的对齐填充**（写入时整体清零，保证可复现）。

### R-3 盘上事件日志的「读 / 消费 / 容量」（2026-11-11 加性；Lead 裁定 O1）

**为什么加**：L4 的高优先事件是**盘上事实**（主区 256 + 借用区 64，一条记录独占一个 512 B 扇区），
掉电后仍在——这正是它存在的理由。但此前本层**只写不读**：全仓没有任何包读该区
（只有 30 的几何避让与 D0 的格式化初始化），于是"写进去没人读"。三个入口把**已有盘上事实**
变成可读/可消费，**不引入新语义**：

| 入口 | 语义 | 判据 |
| :--- | :--- | :--- |
| `stfs_sp_event_scan(ctx, from_slot, max, out[], &n)` | 只读扫描：返回**占用且 CRC 有效**的记录（空槽与撕裂槽都不返回），槽号升序、有界 320 条 | AC-20.14（J2）：逐字段等于盘上扇区；撕裂记录不被返回但计入 `corrupted` |
| `stfs_sp_event_consume(ctx, slot)` | ack：把该槽 `kind` 清 0 = 空槽（**单扇区写**，撕裂只影响本条）；已空 ⇒ `STFS_OK`（**幂等**） | AC-20.14（J3/J4）：只改该槽、邻槽 512 B 逐字节不变、清后 append 复用最小空槽 |
| `stfs_sp_event_capacity(ctx, out)` | 只读容量快照（total / used / corrupted / borrowed_used） | AC-20.14：空区全 0；撕裂计入 `corrupted` 而**不算已用** |

**掉电语义 = O1 清槽（至少一次）**（人类 2026-11-11 裁定）：处置完成但没来得及清 ⇒ 下次**重放**；
**幂等义务归排空器（50/60）**，不归各自下游（排空器是唯一重放者，推给下游等于每个下游各实现一次去重）。
**边界**：清槽后该槽可被 append 复用 ⇒ **槽号不是稳定身份**，去重只能靠记录内容
（kind + subject + offset + length）或下游自己的幂等键。
**禁止**"满了覆盖最旧一条"（会让掉电后的事实静默消失，且无法与"从未发生"区分）。

**不做什么**：本层**不做**轮转/排空调度（属 50/60；2026-12-20 起 **40 挂载期**用本包三原语 `event_scan/consume/capacity` 把 L4→40 事件环排空，50 的 drainer 保留 —— 见 `docs/IMPLICIT-WRITE-HANDLING-2026-12-20.md`）、**不做**去重、**不引入**内存计数器
（`capacity` 刻意逐槽读盘：事件区的真相只在盘上，内存计数与盘上事实一旦分叉又是一处假绿）。

### R-6 魔数上收

`STFS_LEDGER_MAGIC` 由 `stfs.h` 定义（值一致：`0x3147444C53465453`），本包不再
自建副本；若头文件过旧，预处理期 `#error` 明确指出需要 v1.0.1+。

### R-14 副本地址：单点化 + 上报 + 自洽校验（§14.5 对齐批次）

**规则单点化**：副总账/副引导表地址的推导规则（R1 中点对齐、R2 副引导表 = 副总账 + 总账区扇区数）
只有一处实现——`stfs_disk_layout.h` 的三个 `static inline`
（`stfs_layout_secondary_ledger_lba()` / `..._usable()` / `stfs_layout_boot_table_backup_lba()`）。
本包 `safepath.c` 的两处调用点改为调用它们；**包外**（30 的宏、40 的函数）同样只调用，不得重写
（F 段机器强制，含宏包装形式）。

**上报**：`stfs_sp_ledger_from_sector()` 把盘上自描述的 `secondary_lba` / `boot_table_lba` /
`boot_table_backup_lba` 填进 `stfs_safe_ledger_result_t`（v1.1.0 尾部追加）。

**自洽校验（不依赖容量）**：副总账落在对齐格点、两引导表地址非 0、副引导表 = 副总账 + 总账区扇区数、
主引导表 = `STFS_LAYOUT_BOOT_TABLE_LBA`；任一不符即 `STFS_ERR_CORRUPT`。
**"与容量推导一致"**不在本包校验（多取一次容量会改变设备调用次数、动 AC 的可观测面）——
它由**合练 J7** 断言（夹具字面量 == 上报值 == 容量推导），并已用定向变异验牙。

> **为什么不把 `:655` 那条判据也换掉**：它作用在**副引导表地址**上，而 R1 的判据作用在
> **副总账地址**上，二者**不等价**（`sec ≤ X` 不蕴含 `sec + LEDGER ≤ X`）。替换即放宽判据＝行为变更。

### 设备句柄：指针即句柄，无注册表

`stfs_handle_t device` 直接是宿主提供的 `stfs_sp_device_t *`（含三个函数指针 +
`cookie`）。核心因此**不持有任何设备状态**——满足 `INV-3`（状态在调用方），
不存在需要加锁的全局注册表；单线程无锁是 `10-公共约定` §10 的安全默认。

#### 绑定闸门（B9 加性硬化）：句柄得先证明"这块内存是本层描述符"

指针即句柄 ⇒ 内存里是什么就信什么：未初始化的栈块、复用过的堆块、被释放的句柄，
过去都会被当成"三个函数指针 + cookie"**直接下探**（一跳非法地址）。B9 给它加了一道
**加性**闸门 `stfs_sp_device_validate()`（`safepath.c` 导出，`20/FREEZE.md` §7 有实测）：

- `stfs_sp_device_t` 尾部追加 `magic = STFS_SP_DEVICE_MAGIC = 0x31445053u`
  （小端 "SPD1"）与 `reserved2`（保留位，必须为 0）。**前面的成员偏移一字未动**，
  `sizeof` **56 → 64**；
- 判据顺序：`NULL` / 读、写回调为空 / `flags != 0` ⇒ `STFS_ERR_INVALID_ARG`；
  `struct_size != 0 && struct_size < sizeof(stfs_sp_device_t)` ⇒ **`STFS_ERR_STRUCT_SIZE_INVALID`**；
  **只有** `struct_size >= sizeof` 时才去读 `magic`（旧尺寸自述**绝不越界读**）；
  `magic` 不符或 `reserved2 != 0` ⇒ `STFS_ERR_INVALID_ARG`；
- 出口：`stfs_sp_validate_ctx()`、`stfs_sp_offset_attach()`、`stfs_sp_device_can_discard()`
  全部先过闸——**垃圾句柄 ⇒ 如实拒绝且零设备 I/O**（不是崩溃，也不是静默跳过）；
- **边界如实写**：魔数只能证伪"被写过别的数据"，**无法**证明该地址已映射/未被释放——
  那要宿主平台 fail-closed 清零（`40/ledger.c` 的注释同口径）。

> **ABI 口径**：`stfs_sp_device_t` 是**宿主接口**（设计仓 `fs-api-design/stfs.h` 的
> `device_desc_size = sizeof(stfs_sp_device_t)`），尺寸 56→64 ⇒ **ABI MINOR 1.6 → 1.7**。
> ABI 号只存在于**冻结**的 `fs-api-design/stfs.h` / `index.d.ts` / `verify/consistency_check.py`，
> **本包不越权改**；Lead 已在设计仓同步落地 —— 提交 **`71e8b86`**（`STFS_ABI_MINOR` 6 → **7**，
> `STFS_API_VERSION "1.4.0"`，`consistency_check.py` 期望值同步），本仓随后 **bump 子模块指针**。
> 设计仓只按名引用该结构、未钉字段 ⇒ 除 ABI 号外**不存在字段级同步需求**（与交接裁决 **R1** 一并处理）。

### 深度：v1 结构深度 ≤ 2，`AC-20.6` 经守卫直接验证

所有下探都是**迭代**实现（事件区扫描、内核分块读、总账/引导表降级）。v1 最深
结构是"主 → 副"两层（`stfs_sp_check_depth(ctx, 2)`）。`AC-20.6` 的"17 层结构"
因此通过 `stfs_sp_check_depth(ctx, 17) == STFS_ERR_SAFEPATH_DEPTH_EXCEEDED`
直接验证——包内不存在能构造 17 层的结构，本包也不发明这种结构。

### 终局写错误映射：确定性错误透传，其余保守

`TIMEOUT` → `STFS_ERR_TIMEOUT`；`ACCESS_DENIED`/`READ_ONLY`/`DEVICE_WRITE_PROTECTED`
→ `STFS_ERR_DEVICE_WRITE_PROTECTED`；`INVALID_ARG`/`ALIGN_INVALID`/`BUFFER_TOO_SMALL`/
`NOT_SUPPORTED`/`CORRUPT` **原样透传**（如 4Kn 未对齐写：与介质状态无关，"写未发生"
是确定的）；其余一律 `STFS_ERR_INTEGRITY_UNCERTAIN`（保守：可能已写入一半）。

### 超时：三种宿主的真实语义

| 宿主 | 硬性超时 | 说明 |
| :--- | :--- | :--- |
| Windows | ✅ 真正到点必返 | `FILE_FLAG_OVERLAPPED` + `GetOverlappedResultEx(timeout)` + `CancelIoEx` 回收已完成前缀 |
| POSIX | ⚠ 尽力而为 | `pread`/`pwrite` + `poll` 期限；常规文件无法抢占，到点检测发生在 syscall 边界 |
| UEFI | ⚠ **事后检测** | `EFI_BLOCK_IO` 同步调用，固件无法抢占：调用前 `SetTimer(相对 timeout)`，返回后 `CheckEvent`，触发即置 `timed_out=1` 并返回 `STFS_ERR_TIMEOUT`。契约上"超时必返回错误"成立；"wall-clock 不超 100ms"在同步 BlockIo 下**不可能**成立——这是固件能力边界，已如实标注 |

`timeout_ms == 0` 表示用 `ctx->io_timeout_ms`（固定 100 ms），**不是**"不超时"。

### 4Kn 媒体（`BlockSize > 512`）：读跨块、写要求对齐

- 读：跨块边缘经 4 KiB 栈缓冲逐块搬运，任意 512 B 扇区范围可读；
- 写：**要求块对齐**（否则 `STFS_ERR_INVALID_ARG`）。4Kn 上的部分块写需要读-改-写，
  会把撕裂半径扩大到相邻数据，安全路径不做 RMW；
- 后果：v1 布局中事件记录是 512 B 扇区粒度，4Kn 设备上的事件追加会得到确定性
  错误。**4Kn 完整支持属格式 v2 议题**（把事件区粒度提到块级），已记录在案。

### 事件区容量：256 + 64 条

主区 256 条、紧急借用区 64 条。容量只影响"多久耗尽"，不影响正确性；选择偏保守
是因为每条事件都要跨崩溃存续，而排空由上层驱动。耗尽 → 终局
`STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED`，**绝不静默丢弃高优先事件**。
追加写入失败 → 终局 `STFS_ERR_SAFEPATH_APPEND_UNCERTAIN`，**不重试**（重试会制造
第二次不确定）。扫描读失败则传播原错误——此时一个字节都没写，调用方可重试整个追加。

### 零分配与零断言如何被证明

- 核心与两个平台包装的**目标文件**做符号串扫描（`malloc`/`calloc`/`realloc`/
  `operator new` 均不出现）；
- 用户态路径转换用定长栈缓冲、超时不用内核事件对象（`GetOverlappedResultEx`
  直接等文件句柄）——整包不出现堆分配入口；
- 核心与 UEFI 包装可在 `x86_64-uefi` freestanding 下编译（无 libc 也成立）。
- 实现源码（4 个 `.c` + 3 个头）对 `assert` 的**大小写敏感**扫描为空。

---

### R-15 `__KERNEL__` 档是**正式契约**（不是临时开关），2026-11-12

`safepath.h` 的字节操作分派**只有一处**（三档互斥，顺序不可调换）：

| 档 | 条件 | 取什么 | 谁走这一档 |
| :--- | :--- | :--- | :--- |
| ① 内核 | `defined(__KERNEL__)` | `<linux/string.h>` + `<linux/stddef.h>` | drv-linux 的 kbuild（`-nostdinc`） |
| ② 托管 | `__STDC_HOSTED__` 为真 | `<string.h>` | 宿主测试 / 工具 |
| ③ 自由 | 其余（UEFI 等） | 自声明 `memcpy`/`memset` | `-target x86_64-uefi -ffreestanding` |

**为什么 ① 必须排第一**：内核通常也带 `-ffreestanding`（`__STDC_HOSTED__ == 0`），
若把 ① 放在 ②③ 之后，内核档会落回"自声明"分支。

**为什么内核档不能自声明**：内核 FORTIFY 把 `memcpy`/`memset` 定义成**宏**，
自声明 `void *memcpy(...)` 与之相撞 —— T20 kbuild 实测红点：
`fortify-string.h:594:63: error: expected identifier or '(' before '{' token`。
**为什么不能改成 `<string.h>`**：kbuild 传 `-nostdinc`，内核树里没有 libc 头。

⇒ 结论：这一档**只能**取 `<linux/string.h>`，改回去就是编不过（这是设计，不是脆弱）。

**判据（机器，不是人工）**：`20-兼容层与安全路径/build.py` 的**阶段 K**（独立于 UEFI 段）：
- 正例：`-D__KERNEL__ -ffreestanding -nostdinc -nostdlibinc -I test/kfake` 编 `safepath.c` ⇒ EXIT=0；
- 负例：把内核档临时改回 `<string.h>` ⇒ **必须编不过**（夹具 `test/kfake/poison/string.h` 是一条 `#error`）；
- 单跑：`python 20-兼容层与安全路径/build.py --kernel-tier-check`。
- ⚠️ **不能**把它塞进 UEFI 那段：UEFI 走 ③ 档、内核走 ① 档，混在一起会让
  "UEFI 编过"冒充"内核档也对"。

**残留风险（已写进头文件注释）**：内核模块构建若漏了 `-D__KERNEL__`，会落回 ③ 档自声明、
FORTIFY 撞宏**又回来**，而报错指向 `fortify-string.h`、不指向"你忘了 `-D__KERNEL__`"。

### R-16 写落介质（durability）：一个写块、两种调用形状（2026-12-14）

**病根**：`safepath_platform_user.c` 旧注释写「写后**显式提交**」，全文件却 0 次
`FlushFileBuffers` ⇒ `WriteFile` 完成只代表数据进了**系统缓存**；上层
（`tools/stfs_use.c:1515`、`tools/d0_mkfs.c:343` 经 `stfs_sp_offset_attach`）把
「写回 0」当成「已在介质上」。真盘症状：镜像全对、真盘 ≥64 KiB 必挂。

**形态**（人类 2026-12-14 裁定：不要两份实现，合成一个写块）：

- **单笔写** ⇒ 句柄在打开时带 `FILE_FLAG_WRITE_THROUGH`：`WriteFile` 返回即已落介质
  （write-through 语义；POSIX 无等价标志 ⇒ 单笔走 `fsync`）；
- **批量写** ⇒ 第一次在批量里写某设备时，用 `ReOpenFile` 从写穿句柄重开一个**缓冲**
  句柄；批量内只进缓存，`batch_end` 深度归零时一次 `FlushFileBuffers`（barrier 语义）；
- 两种形状走**同一个写块与同一个提交点** `stfs_sp_write_commit_point`：提交点只问
  「这一笔是否还只在缓存里」（`stfs_sp_platform_write_buffered`），不复制写代码；
  槽满/重开失败 ⇒ 该笔仍走写穿句柄（已落介质，只损失攒批），不会中途报错。

**提交点**：`write_sectors` 返回前（单笔；写穿句柄下就是 `WriteFile` 完成）/
`batch_end`（批量）/ `close`（批量未收尾时先 flush 再关）。

**线程前提**：批量作用域是**线程局部**的；产品路径（`tools/stfs_use.c`、
`tools/d0_mkfs.c` 及其上的 30/40/50/70）**零线程创建**（`CreateThread|_beginthread|
`pthread_create|std::thread` 0 命中），且每个工具只 `stfs_sp_user_open` 一次、offset 包装
共享最内层设备 ⇒ 一个线程只有 **1 台**平台设备。作用域槽表上限 8 是**性能参数**：
槽满时该笔立刻提交（落盘保证不变，只损失攒批），不会「跑到一半报错」。

**开关**：默认 **off（opt-in）**。`STFS_SP_DURABILITY=1|on|yes|true` ⇒ 落介质；
其它/未设 ⇒ 零 flush、逐字旧行为。环境变量在**首次进入**读一次（判据里 `getenv=1`，
写路径 0 次 getenv）。为什么默认 off：见下产品读数（条件① 的 <2× 未满足）。

**判据与夹具**：`test/write_durability.c`（`build.py` 阶段 7 跑 `assert`；Windows 才跑）。
只计数钩子 `-DSTFS_SP_TEST_HOOKS` 只数「提交入口被调用几次 / 环境读了几次」，不改变行为。

```bash
# 语义判据（on/off 同一二进制，仅环境变量不同）
python build.py --skip-tests          # 阶段 7 自动跑两遍 assert
# 读数（四种调用形状 + 写次数 + 磁盘层字节）
zig cc -std=c11 -O2 -DSTFS_SP_TEST_HOOKS -I. -I../fs-api-design \
    test/write_durability.c safepath_platform_user.c -o build/write_durability.exe
set STFS_SP_DURABILITY=1 && build/write_durability.exe bench <64MiB 镜像>   # on
set STFS_SP_DURABILITY=0 && build/write_durability.exe bench <同镜像>       # off
```

**读数（本机 8 TB HDD 上的镜像文件；中位数）**：

| 形状 | on | off（旧行为） | on/off | 提交次数/笔 | 设备收到字节（on） | 设备收到字节（off） |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 笔 512 B | 458.3 µs | 20.4 µs | 22.5× | 1 | 4 096 | 0 |
| 1 笔 64 KiB | 481.3 µs | 27.4 µs | 17.6× | 1 | 65 536 | 0 |
| 1 笔 4 MiB | 52.9 ms | 1.100 ms | 48× | 1 | 4 194 304 | 0 |
| 一批 32×64 KiB | 60.4 ms | 0.405 ms | 149× | 1（整个批量） | 2 105 344 | 0 |

**落盘证据（不是「只报快」）**：`IOCTL_DISK_PERFORMANCE.BytesWritten`（磁盘驱动层
字节数）在 `write_sectors` **返回时**已增加 ≈ 载荷（4 MiB ⇒ +4 194 304 B；batch 32 ⇒
2 105 344 B；512 B ⇒ 4 096 B = 一簇）；off 路径同一窗口为 **0**（数据只在系统缓存）。
同一条判据也能证伪「返回成功但没落盘」。**未验证掉电**：没有做断电等价操作；
证据止于「字节已到设备（驱动层）+ 写穿/FlushFileBuffers 成功返回」，不等于 platter/闪存单元。

**产品路径读数**（条件①：on/off < 2× 才允许默认 on）：

| 负载（现成命令） | on | off（旧行为） | 比值 |
| :--- | ---: | ---: | ---: |
| `d0_mkfs --whole-disk --image --table gpt --start-lba 2048 --count-sectors 134215646`（64 GiB 卷） | 244 ms | 21 ms | 11.6× |
| `stfs_use --image --start-lba 2048 --count-sectors 262144 putpat` ×32（各 368 次设备写） | 5 435 ms | 1 264 ms | 4.3× |

> 同一命令重复测（HDD 缓存/温度敏感）：d0_mkfs 64 GiB 的 on/off 出现过 7.5× / 11.6× /
> 56× 三个量级，**每次都 >2×**；上表取最后一遍。stfs_use 的 4.3× 来自把镜像**显式写零**
> 后再格式化（避免 NTFS 延迟清零与写入竞争污染读数）。

⇒ 两个产品负载都 >2×（且重复测都 >4×）⇒ **默认 off（opt-in）**，产品路径行为与旧版
逐字相同；需要落介质时显式设 `STFS_SP_DURABILITY=1`。开启默认 on 的**前置**：40/50 用
`stfs_sp_user_write_batch_begin/end` 把「一次事务的多笔」包成一个批量（登记为本单必接项，
不在本单）。在此之前不把默认打开——不能悄悄让产品慢 4–10×。

## 五、测试覆盖

| 用例 | 覆盖 | 关键断言 |
| :--- | :--- | :--- |
| `AC-20.1` | 七个 vtable 入口各自独立可用 | 读写/校验/总账/引导表/内核/事件逐一调用成功 |
| `AC-20.2` | 超时必返错 | 读 `read_calls == 1`；写 `write_calls == 2`、耗时 ∈ [2×100ms, +余量) |
| `AC-20.3/4` | 两段式 + 补充登记 | 返回 `-130`、`succeeded=1`、`registered=1`；盘上事件记录字段与 CRC 逐项核对 |
| `AC-20.5` | 重试失败即终局 | 写保护 → `DEVICE_WRITE_PROTECTED`；一般错误 → `INTEGRITY_UNCERTAIN`；均恰好 2 次写 |
| `AC-20.6` | 深度上限 | 16 通过 / 17 `DEPTH_EXCEEDED` / 0 `INVALID_ARG` |
| `AC-20.7` | 降级可见 | 篡改主总账一字节 → `from_secondary=1` 且取到副总账 `txn_id`；两本皆坏 → 终局；引导表副本同理 |
| `AC-20.8` | 借用紧急空间 | 256 条不借用 → 第 257 条 `borrowed_emergency=1` → 全满 `EVENT_LOG_EXHAUSTED` |
| `AC-20.9` | 追加不确定性 | 超时/写保护 → `APPEND_UNCERTAIN` 且事件写调用恰好 1 次；扫描读失败 → 传播 `TIMEOUT` |
| `AC-20.13` | CRC32C 一致性 | 12 组向量（空、`123456789`、全 0/全 FF、递增、1000 B LCG、非 4 字节对齐长度）；软件路径与硬件路径结果必须相同 |
| `AC-20.14` | **盘上事件日志的读 / 消费 / 容量**（J2/J3/J4） | J2 scan 逐字段等于盘上扇区、撕裂记录不被返回但计入 `corrupted`；J3 consume 只改该槽（邻槽 512 B 逐字节不变）+ 重复 consume 幂等；J4 清槽后 append 复用**最小空槽**；越界槽/空出参如实拒绝。三条定向变异各自被抓（scan 不校验 CRC / 清错槽 / kind 写成 1） |
| 边界 | 入参纪律 | `ctx` 固定字段/`opts`/`out.struct_size`/扇数上限/越界范围/低优先 kind → `FORBIDDEN`/空卷 → 明确错误 |
| 内核读 | 三条非正常路径 | 缓冲不足不截断、内容损坏 `CORRUPT`、中途超时且 `sectors_done` 为部分值 |
| UEFI 后端 | 假 `EFI_BLOCK_IO` | 512 B 块读、4Kn 跨块读、4Kn 未对齐写、块对齐写、只读映射、事后超时、块大小 100 → `NOT_SUPPORTED` |
| UEFI media 布局 | **规范布局金标准字节镜像** | 手写 UEFI 规范字节序列（**与本结构体成员序无关** ⇒ 能证伪结构体）→ `media_id` / `sectors_per_block` / **`capacity_sectors == 262144`**；旧定义（`last_block` 为 `u32`@20）在此**必红**。来历：L2 真固件冒烟发现该字段宽度/偏移不符规范，见 `FREEZE.md` §0.1 末两行 |
| 用户态后端 | 真实临时文件端到端 | UTF-8 路径 → 总账/引导表/内核读 + 写回校验 + 容量越界 |

> 测试使用 UBSan（zig 默认 Debug 模式）**实际抓到过一个真实缺陷**：用户态路径
> 编码混用（`GetTempPathA` 的 ANSI 结果当 UTF-8 传）导致打开失败。已修正为
> OS 侧宽字符 API + 传给 `stfs_sp_user_open` 前显式转 UTF-8，并把
> `ERROR_PATH_NOT_FOUND` 等映射为 `STFS_ERR_NOT_FOUND`（原先一律 `CORRUPT`，
> 不可诊断）。

---

## 六、边界与不做的事（避免各自解释）

- **不做策略**：无缓存、无分配、无调度、无重试策略配置；`allow_quick_retry` 是
  保留字段（传 0 不改变行为，重试不可关闭）。低优先事件入 L4 一律
  `STFS_ERR_SAFEPATH_FORBIDDEN`。
- **不做路径解析**：安全路径只认簇号与 LBA（本包 v1 只用 LBA）。
- **不定义**（见 `10-公共约定` §10）：并发模型与锁粒度、崩溃一致性分级保证、
  配额/send-recv/SMB 锁语义、NAND 缓存、SSD 优化层。本包按"单线程无锁"
  这一安全默认实现，不自行发明其余语义。
- **格式 v2 议题**（已在上面记录，不擅自实施）：4Kn 事件区粒度、事件区容量扩展、
  事件区轮转/排空协议（属上层）。

---

## 七、维护

1. 改公共约束只改 `10-公共约定.md`；改 ABI 只改 `stfs.h`（API 仓库）。
2. 本包只负责：磁盘格式 v2 常量/结构（`stfs_disk_layout.h`）+ 实现 + 平台包装。
3. 新增验收标准沿用 `AC-20.<序>` ID 前缀；实现完成的项在 `开发包.md`
   的"实现状态"小节标记 `[x]`，不删除原条目。
4. 改动磁盘布局必须同步更新本 README 第三节与本包内的偏移断言——
   二者不一致即视为格式漂移。

## 消费面声明（2026-12-14）

本包的公开导出里有一组**不对外承诺**的面，目的是防止后来人把「能调」当「能用」：

- **仅供测试/运维断言面（c）**：stfs_sp_crc32c_sw、stfs_sp_crc32c_hw_kind。
  头注释已写明「测试与运维用它把硬件路径有没有生效变成可断言的值」。
- **包内/跨包内部面（b）**：stfs_sp_event_scan、stfs_sp_event_consume、stfs_sp_event_capacity（事件面）；
  stfs_sp_verify_crc32c、stfs_sp_check_depth、stfs_sp_placement_start_lba。它们有包内/跨包 .c 调用点，但无产品路径消费者；
  事件面的产品入口是目录变更通知（P-27），今天**如实拒绝**，不是缺口修复项。

完整分类、每条 file:line 与判据：docs/API-CONSUMER-CLASSIFICATION-2026-12-14.md §4；
台账：verify/api-consumer-baseline.txt；闸门：python verify/api_consumers.py。
