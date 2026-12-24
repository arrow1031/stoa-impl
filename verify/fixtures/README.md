# 共享夹具 `verify/fixtures/`（三包共用）

> **归属**：共享工程设施 → **底层**（见 `COORDINATION.md` §1.3 / §2）。
> 其他流**只读引用**：需要改动时在 `COORDINATION.md` §7 记一行请底层落地。
> 本目录**不属于任何实现包的交付面**，改动不触发各包冻结重跑（但必须让三包与合练继续全绿）。

## 它是什么

一份**最小可挂载卷镜像**（默认 128 MiB）＋ 一个包 20 设备（指针即句柄）＋
一张"夹具写下了什么"的**事实表**（`stfs_fx_facts_t`），供跨包比对。

存在理由（环节1 首次合练的缺口之一）：20/30/40 原先各自在测试里自建镜像，三套互相对不上，
"40 只读挂载读到的 == 20/30 写下的"这类**跨包不变量**因此无法机械断言。

## 它只声明什么（**唯一来源**）

| 只声明 | 说明 |
| :--- | :--- |
| **卷参数** | `STFS_FX_VOLUME_SECTORS`（扇区数）；簇大小由 `stfs_fx_init(v, image, bytes, cluster_size)` 的实参给出 |
| 镜像内容布局 | 兼容区 / 主总账 / 引导表（主）/ 事件区 / 副总账 / 引导表（副）/ 一个 3 扇区内核文件；**不含**元数据表与坏道位图（那属"可写挂载才建立的东西"） |
| 注入旋钮 | 延迟、按序失败、写保护、普通错误（与包 20 测试设备同族语义） |
| 观测计数 | 读/写调用数、数据写/事件写、最后写入 LBA |

## 它刻意**不**声明什么（避免成为第二个实现点）

| 不声明 | 归谁 | 理由 |
| :--- | :--- | :--- |
| **卷几何**（数据区起点、分段、位图位置） | 包 30 的 `stfs_st_geometry_default()` | `10-公共约定` §14.4：一条规则只有一个实现点。夹具只给**卷参数**，几何一律经该入口推导；合练里也是这么用的（`joint_mount()` 把 `geometry.segment_count` 留 0 → 由 30 推导） |
| 副总账 LBA 的**推导公式** | 包 20 的 `stfs_disk_layout.h`（拟导出单点，见 §14.5） | 夹具用**字面量** `STFS_FX_SECONDARY_LBA` 写盘：这是**有意的测试侧独立复算**（能抓常量漂移），§14.4 明确允许且鼓励；但它**不是**实现点，不得被别的包当公式引用 |

## 三处同值字面量的收敛（U3 / B2）

原先"128 MiB"这个值在三处各写一遍：**夹具**、`20-.../test/test_device.h`、`30-.../test/test_device.h`。
漂移时跨包比对会"对不上"，且谁都不报错。现在：

| 位置 | 现状 |
| :--- | :--- |
| `verify/fixtures/stfs_fixture.h` | **唯一来源**：`STFS_FX_VOLUME_SECTORS` |
| `20-.../test/test_device.h` | `TD_VOLUME_SECTORS = STFS_FX_VOLUME_SECTORS`（名字保留，`test_main.c` 零改动） |
| `30-.../test/test_device.h` | 同上（U3 只收敛了 20 侧，30 侧由 B2 补上） |

> 包 40 的测试卷（`T_SECTORS = 200000`）**不在此列**：它是包 40 自己的测试卷尺寸
> （刻意不同，用于验证另一档几何），不是对最小夹具卷参数的复制。

## 怎么用

```c
#include "stfs_fixture.h"

static uint8_t image[STFS_FX_VOLUME_SECTORS * 512u];   /* 静态，不占栈 */
static stfs_fx_volume_t vol;

stfs_fx_init(&vol, image, sizeof(image), 4096u);
stfs_fx_build_minimal(&vol);          /* 写盘 + 填 facts */
stfs_fx_reset_counters(&vol);

/* 让包 20 的 L4 读到它（填一个合法的安全路径上下文）： */
stfs_safe_context_t safe;
stfs_fx_mk_safe_ctx(&vol, &safe);
```

在自己的 `build.py` 里引用（**头**走 `-I` 搜索路径，**实现**走 `link_only`）：

```python
includes=[..., "verify/fixtures"],
# 共享设施源不属于任何实现包 ⇒ 写成 `verify/...`；存在性由 check_deps.py 单独校验
link_only=[..., "verify/fixtures/stfs_fixture.c"],
```

> **不要**把 `stfs_fixture.c` 塞进 `SPEC.tests`：`tests` 的语义是"本包的测试源"，
> 那是把**依赖**说成**自有**（包 50 首步曾因当时的规范缺口这样临时处理过，
> 现已在 `10-公共约定` §14.1 明确 `link_only` 可引共享设施源，见 §7 #35/#38）。

## 明确不做（各有先例）

1. **不自建第二份夹具**——已发生过一次（30 流曾按报告写 `stfs_minvol.h`，发现权威夹具已存在后删除）。
2. **不在这里放实现逻辑**：夹具只造镜像与注入错误，不替任何包做判断。
3. **不引入第二套几何数字**：需要"另一套数字"时，只能是**测试侧独立复算**，且不得成为第二个实现点。

## 可挂载卷：`stfs_mountable.h/.c`（2026-11-13，Lead 裁定 (a)）

`stfs_fixture.c` 造的是"**最小可读**镜像"（总账 + 引导表 + 内核文件，**没有元数据表**）。
"已挂载且有可渗透子树"是**多个判据的共同前提**（渗透调度的 pending/batch、reclaim/compact/defrag
的决策面、05 的目录/文件面端到端……），于是本夹具补上"**可挂载卷**"这一层。

### 怎么造一个可挂载卷（最小步骤 —— 也是实现的顺序）

1. **零镜像 + 设备**：`calloc(sectors × 512)`，再 `stfs_fx_init(&m.fx, image, bytes, cluster_size)`
   （复用包 20 的指针即句柄设备，注入旋钮也一并可用）；
2. **填 40 的挂载上下文**：`storage.safe`（device / cluster_size / io_timeout_ms / max_depth）、
   `storage`（cluster_scratch / cache_memory / geometry）、`stage_memory`、`obj_scratch`、
   `host`（alloc/free/now_ns/query_states）；
   ⚠️ `stage_bytes` / `obj_scratch_bytes` **必须**用 40 的两个公开公式
   `STFS_META_STAGE_BYTES(payload)` / `STFS_META_OBJ_SCRATCH_BYTES(payload)`，
   少一字节挂载就回 `BUFFER_TOO_SMALL`（`40/ledger.c:2145-2155`）。**不要自己拍一个"够大"的数**；
3. **分配器边界必须在挂载之前就位**（挂载期建表就会申请簇）：用包 30 的
   `stfs_st_geometry_default()` 累加各段扇区数 ÷（cluster_size/512）得到簇数上界；
4. `stfs_meta_ledger_format()` 写总账（`root_log_cluster` / `checkpoint_cluster` 是**格式约定**，
   夹具不发明数字）；
5. `stfs_meta_volume_open()` 挂载。**空卷要能自动建表 ⇒ 必须设 `STFS_META_OPEN_INIT_TABLES`**
   （`40/ledger.c:2245-2261`：`tables_present == 0 && !read_only && INIT_TABLES` ⇒
   `stfs_meta_tables_create()`，并置 `status.tables_created = 1`）。
   **不设这个标志且卷上没有表 ⇒ 挂载失败**（不是"静默只读"）；
6. 之后就能用 40 的公开面建目录/文件；`stfs_meta_tree_delete()` 整树标记后
   `stfs_meta_tree_pending() > 0` 即"可渗透态"。

> **第 5 步是查过的事实，不是猜的**：本次先核了 `40/ledger.c` 的建表分支再动手 ——
> 最小镜像（无表）在读写挂载 + `INIT_TABLES` 下**由挂载自己建表**，不需要先跑 `volume_format`；
> 表建好之后不设标志也能正常重挂（表已在盘上）。

### 用法

```c
#include "stfs_mountable.h"

static stfs_mnt_t m;
static stfs_meta_context_t mctx;              /* 40 的上下文（调用方给内存） */

stfs_mnt_init(&m, 262144u, 4096u, &mctx, (uint32_t)sizeof(mctx));
stfs_mnt_format(&m, "my-vol", 40u, 41u);      /* 两个地址是格式约定，不是夹具发明 */
stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES);  /* 空卷建表 */
stfs_meta_slots_attach(stfs_mnt_ctx(&m), slots, 16u);   /* 之后才能拿目录/文件句柄 */
/* …建目录/文件、整树删除、跑调度… */
stfs_mnt_unmount(&m);
stfs_mnt_release(&m);
```

夹具另外给两件**只属于夹具**的东西（不是生产语义）：

- `stfs_mnt_reserve_tail(m, n)` —— 从尾部保留 `n` 个簇（例如给自己造一块日志区），返回首簇；
- `stfs_mnt_query_states()` —— 顺序分配器的近似状态（`first < alloc_next` ⇒ USED），
  用于"归还落地了吗"这类**测试侧**判定。生产侧的状态通道是 40 的 `host.query_states`。

```python
includes=[..., "verify/fixtures"],
link_only=[..., "verify/fixtures/stfs_fixture.c",
           "verify/fixtures/stfs_mountable.c"],
```

### 谁在用（今天的事实）

- `05-API装配层/test/test_penetrate.c`：建卷 → 建目录/文件 → 整树删除 → **没接线 ⇒ NOT_SUPPORTED 且不动节点**
  → 接线（50 日志 ctx 装进桥）→ 一轮 `pending 1→0`、`batch_id = 1`、盘上 +1 条留痕
  → 同桥回读端扫出**真实待扫簇**（`clusters_pending == 3`）。

### 明确不做

1. **不给生产代码加"测试开关"**（如 `for_test`）：造卷只走 `ledger_format` / `volume_open` 这些**既有公开面**；
2. **不碰任何 `*_internal.h`**：夹具是"另一个消费者"，不是包内 SPI；
3. **不替包 30/40 做判定**：几何/建表/渗透全调所有者的入口，夹具只提供内存与边界。
