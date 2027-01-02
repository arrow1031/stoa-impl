# 包 30 冻结记录（Freeze Record）

> **本文件即动作 30 的冻结公告**：以下钉死的提交与格式版本，即下游
> （`40`/`50`/`70`/`80`）可依赖的稳定界面；任何行为或磁盘布局改动都必须重新走一遍
> 本记录第 3 节的验证并更新本文件。

---

## 0. 冻结次序（先看这段）

| 项 | 值 |
| :--- | :--- |
| 本次冻结 | **首次冻结（一期 · 环节1 只读最小可跑之前）** |
| 基线提交（新增本记录的那次） | `20f82a0` |
| 其上的跟进提交 | `8a50753`（补 CI 证据）、`4643593`（R-8 位图分片可信性改用盘上 epoch，格式升 v2）、`5ac7906`（清旧布局注释）、`6dbe4e6`（补格式升级用例，变异测试扩到 11/11）、`36a502a`（README 常量表修正）、`272336c`（CI 证据改 #8~#14） |
| 当前指针 | **以父仓 gitlink 为准**：meta 仓下 `git ls-tree HEAD stoa-impl`。本记录提交后指针即指向本记录所在提交（或其后续跟进，列于上一行） |
| 规范锚点 | tag `v1.0.1`（= `stoa-api-design@b6df004`，ABI 1.1） |
| CI 证据 | run **#8** ~ **#15** 全 success（#8 = `20f82a0` 冻结提交；#15 = `272336c`） |
| 与上层的联跑证据 | 聚合验收「包 20 + 包 30 同跑」通过（见 §3 证据矩阵） |

> ⚠️ **本文件只描述"首次冻结"**。最小可用状态做完、经过**合练**之后，预期还会有一次
> 对齐重构，那将产生**第二次冻结**：届时请新增记录或追加一节，
> **不要覆盖或改写本节的首次冻结事实**。

### 0.1 后续变更留痕（只追加）

> 首次冻结的事实（基线 `20f82a0`、跟进提交、CI `#8~#15`）**一字未改**，仍是对比基准。
> 本节记录**首次冻结之后**落地的改动；只追加，不覆盖。

| 日期 | 变更 | 性质 | 证据 |
| :--- | :--- | :--- | :--- |
| 2026-09-26 | **夹具几何来源收敛（U3，统筹代改）**：`test/test_device.h` 增 `#include "stfs_fixture.h"`，`TD_VOLUME_SECTORS` 由字面量 `262144u` 改为 `STFS_FX_VOLUME_SECTORS`（**值未变**，宏名保留以免动 `test_main.c`）；`build.py` 的 `includes` 增 `"verify/fixtures"`（多一个 `-I`） | **测试侧、行为中性**（数值不变；`sources` / `headers` / 实现零改动）⇒ 按 §5 属"允许"，且**无需第二次冻结** | 本包六阶段 **781 项 / 0 失败**；`check_deps.py --link-smoke` A~F PASS（自检 21/21）；合练 **146 项 / 0 失败**；`run_all.py` 退出码 0；CI run **#34**（`e1abad6`）success |
| 2026-09-26 | 本行由**统筹代记**（`COORDINATION.md` §7 #17；§2 权属表规定 `30-存储抽象层/**` 的唯一修改者是 30 流） | —— | **已追认（2026-09-26）**：见 `COORDINATION.md` §7 #32；追认不改变任何事实，只是包主确认 |
| 2026-09-26 | **规范锚点升级：tag `v1.0.1`（ABI 1.1） → tag `v1.1.0`（ABI 1.2）**（API 尾部追加副本地址，MINOR）。**首次冻结的对比基准不因此作废** | 上游 ABI MINOR（加性） | API 仓 `CHANGELOG.md` v1.1.0 节 |
| 2026-09-26 | **§14.5 对齐批次 (a)：消除本包的规则重写**。`stfs_storage_layout.h` 的 `STFS_STORAGE_SECONDARY_LBA()` 原先把包 20 的容量推导**又写了一遍**（注释自陈"与包 20 的实现规则一字不差"），现改为**别名**：展开即调用包 20 `stfs_disk_layout.h` 的 `stfs_layout_secondary_ledger_lba()`（规则的唯一实现点）。**宏名保留**，`storage.c` 调用点零改动；几何仍只有 `stfs_st_geometry_default()` 一份推导 | 交付面（`stfs_storage_layout.h`，磁盘布局头）；**行为零变化**（同一公式） | 本包六阶段 **781 项 / 0 失败**；F 段重写提示清零（该模式此后由机器拦下，含宏包装形式） |
| 2026-09-26 | 以上两行同为**统筹代改** | —— | **已追认（2026-09-26）**（见 `COORDINATION.md` §7 #32） |
| 2026-11-12 | **`stfs_st_flush_result_t` 尾部加性追加 `uint64_t bytes_flushed`**（API 的 `stfs_flush_result_t` 有该字段而本层不报 ⇒ 装配层只能填恒 0，读 0 会得出"刷了 0 字节"）。口径 = `shards_written * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`（每片一次整记录写，布局头静态断言钉死 1024 B）；**结构 16 → 24 字节**，旧调用方按 `sizeof` 填 `struct_size` 故无需改（全仓调用点已核） | **交付面加性变更**（`storage.h` 结果结构尾部；**磁盘布局零改动**、行为零改动）⇒ 按 §5 属"必须重跑验收"，已跑 | 本包 **1199 项 / 0 失败**（原 1184，+15 = AC-30.19）；变异"把累加那行注掉"**真红**（`FAIL test_main.c:1809/1811`，RUN_EXIT=1）；`AC-30.19` + README R-11 |
| 2026-11-13 | **表面收窄批（本包首个内部头）**：新建 `storage_internal.h`（**包内 SPI，不进公开 ABI**），把三个"库外零消费者"的声明**原样**挪进去 —— `stfs_st_batch_run` / `stfs_st_batch_run_ring`（含 `stfs_st_slot_decode_fn` 回调类型）/ `stfs_st_discard_clusters`；`storage.h` §11 与 §S2 的对应声明删除、原处留下"已挪至内部头 + 上层该走哪个公开入口"的说明；本包调用者（`storage.c` / `test/test_main.c` / `test/test_discard_s2.c`）补 `#include "storage_internal.h"` | **可见性收窄（加性纪律允许）**：① 三条符号库外消费者 = 0（剥注释全仓扫描，40/50/70/80/05 与 tools/driver 皆 0）；② **不是删除**，是挪到本包内部头，**实现一行未改、签名一字未改**；③ 本文件追加本条记录 | 本包 **1207 项 / 0 失败**（与收窄前同值）；举证命令：`grep -rn "stfs_st_batch_run\|stfs_st_discard_clusters\|stfs_st_batch_run_ring" tools windows-driver linux-driver B0-EFI只读驱动 05-API装配层 40-元数据引擎 50-日志体系与恢复 70-文件块与分配 80-翻译层与热缓存 2>/dev/null` ⇒ **空**；裁定依据 `STFS-COORD/15-C债务裁定-lib-20-30.md` |
| 2026-11-13 | **读侧修复收窄**（Lead 批准）：`st_read_cluster_checked` 在 `STFS_VERIFY_CRC32C_AND_REPAIR` 下**新增前提** —— 命中 `st_cluster_is_unwritten()`（本层已有事实：该簇从未写过）⇒ **不修复**、**不登记位图**、读错误与位置原样上浮、**零设备写**。同时把口径写清：**默认 = 写入触发修复（AC-30.13）**；`AND_REPAIR` 是**读侧可选升级**，前提 = 调用方确认该簇**应当有数据**（30 不持分配视图，不越权到 70） | **行为收窄（安全方向）**：只减少"对未写簇的整簇写 0"这一个动作；**已写簇**的 AC-30.3 三段行为一字未改；磁盘布局零改动 | 本包 **1215 项 / 0 失败**（原 1207，+8 = AC-30.3 第 ④ 段）；变异"去掉这道前提"⇒ **5 条断言真红**（`test_main.c:552/554/555/556/566`，RUN_EXIT=1）；`README.md` R-12 + AC-30.3 第 ④ 段；判据口径：`AND_REPAIR` 读未写簇 ⇒ `repairs_attempted` 不增 + `write_calls` 不增 + 设备轨迹零写 |
| 2026-11-20 | **位图缓存的事实大小进 ctx（`cache_bytes`）+ open 时 fail-closed**：`stfs_st_context_t` 尾部加性追加 `uint32_t cache_bytes`；`stfs_kernel_st_config_t` 的 `reserved0` **改名**为 `cache_bytes`（类型/偏移 188/总长 216 B 不变）；05 适配器加一行映射；`stfs_st_open` 在**任何设备 IO 之前**校验 `cache_bytes ≥ slot_count × STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`，`cache_memory != NULL && cache_bytes == 0` ⇒ **拒**（0 不是"没给"），`cache_memory == NULL && cache_bytes != 0` ⇒ `INVALID_ARG` | **加性变更 + 行为收窄（安全方向）**：既有 ctx 字段偏移全不变；`struct_size` 校验零改动；**老调用方（cache_memory 非 NULL 但 cache_bytes=0）会被拒** —— 故意的 | 本包 **1256 项 / 0 失败**（原 1242，+14 = 「位图缓存的实际大小契约」）；05 侧三条布局断言（`sizeof==216` / `off(cache_bytes)==188` / `off(cache_memory)==192`）与单测全绿；`README.md` R-15 |
| 2026-11-13 | **批量读写按段切分（根因修复）**：`stfs_st_read_clusters` / `stfs_st_write_clusters_headed` 原来只映射**首簇**再**一次线性 IO**，而数据区**分两段**（`stfs_st_cluster_lba` 是分段映射）⇒ 跨段批次写到错误 LBA（落在**段间 gap**、紧挨副总账区）且**返回 OK**；读方向**返回 OK 却静默回 gap 里的旧字节**。修法：按段切分（`st_seg_run()`，`run = min(left, 该段剩余)`），每段各自映射 + 一次 IO；`run == 0` ⇒ 拒绝（fail-closed，不静默截断）；写侧 `bad_cluster`/`bad_lba` 指向真正失败那段的起点 | **静默数据损坏 + 污染段间 gap**（实测 n=2 **未触及副总账**：副账首扇区逐字节未变；越界上界 `(n-k)*cs`，n ≤ 32 时 ≤ 248 扇区 < gap 的 1031 扇区，踩进副账需 n ≥ 130）；**磁盘布局零改动**、`stfs_st_cluster_lba` 语义零改动、40 零改动 | 本包 **1242 项 / 0 失败**（原 1228，+14 = 边界用例）；**修复前该用例先红**（4 条断言）；探针 `.tmp-kcast/probe_batchx.c`：`first=7830 lba=130033 / first+1 lba=132609`、`write rc=0 但 7831 读回 -6`、`read_clusters rc=0 却读到 0x11`；变异「`st_seg_run` 永远返回 left」⇒ 4 条断言真红；`README.md` R-14 |
| 2026-11-13 | **观测面补两个真正的按簇计数**：`stfs_st_stats_t` **尾部加性追加** `clusters_read_total` / `clusters_written_total`（旧字段偏移不变），并在 `cluster_reads/cluster_writes` **字段旁**写明口径 —— 它们的覆盖范围不统一（范围读写按簇 +N、单簇写与批量写**历史上不计数**、批量读 `+= n`）⇒ **既不能当簇数也不能当调用次数**。新计数覆盖所有路径、一律按簇 | **交付面加性变更**（`storage.h` 统计结构尾部；磁盘布局零改动、既有行为零改动） | 本包 **1228 项 / 0 失败**（原 1215，+13 = 观测口径用例）；变异"把 `clusters_written_total` 改成按调用计"⇒ **判据真红**（`+1 != +3`，`test_main.c:2609`，RUN_EXIT=1）；`README.md` R-13 |
| 2026-11-13 | **同一批的取证澄清（写给后来者，免得再判错）**：40 报的"一次 128 KiB 追加 reads=46719 / writes=23290"**不是**这条读侧修复造成的 —— `STFS_VERIFY_CRC32C_AND_REPAIR` 全仓**零生产调用者**（只有本包 `test/test_main.c` 三处），40 实测 `repairs_attempted = 0`；2 读 1 写的形态来自**读-改-写**（`st_write_cluster_span` 在 `len < payload_bytes` 时每笔先读一次再整簇写回） | 记账（无代码变更） | `grep -rn "STFS_VERIFY_CRC32C_AND_REPAIR"` ⇒ 仅本包测试；40 供 `stfs_st_stats()->repairs_attempted/succeeded` 可直接核 |
| 2026-12-09 | **判据② 顺序请求合并（加性、默认关）**：`storage.h` 尾部加性追加 `stfs_st_reqmerge_set/get`（两个新符号，既有声明/结构零改动）；`st_read_range` / `st_write_range` 在开关打开时把整簇连续段合成一次设备请求（窗口 128 KiB，读用调用方目的缓冲/簇工作区富余做暂存，写用 `cluster_scratch + cluster_size` 富余做 staging），失败时读退回逐簇重放、写只报段首簇 | **交付面加性变更**（新增开关符号；默认 0 = 旧路径逐字不变；磁盘布局零改动）| 本包 **1256 项 / 0 失败**（与改前同值）；离线 RAM 设备 1 MiB：读 **257→8**、写 **257→9**，数据 sha256 相等；C3 A/B（同镜像副本、开关关）`getfile` 22/1,139,200、`putpat 4K` 20/81,920/132/249,856 **逐字相同**；`README` R-16、`tools/reqmerge_bench.c` |
| 2026-12-09 | **判据② 的调用方侧配套（纯宏，加性）**：`storage.h` 追加 `STFS_ST_REQMERGE_WINDOW_BYTES`（窗口的**唯一事实源** = 128 KiB）与 `STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(cluster_size)`（= 1 簇 + ceil(窗口/载荷) 个整簇镜像；4 KiB 簇 ⇒ **34 簇 = 139,264 B**）；`storage.c` 的私有 `ST_REQMERGE_BYTES` 改为该宏的短名（同一数字只写一处 —— 此前头里写 64 KiB、源里 128 KiB，已经漂移过一次） | **交付面加性（纯宏）**：无新符号、无结构改动、无 ABI 变更、磁盘布局零改动；默认路径行为零变化 | 本包 **1256 项 / 0 失败**（与改前同值）；`tools/stfs_use putpat 1 MiB`：关 **52** 写 / 开 **28** 写（详见 `README` R-16 的三行表 —— **30 层合并本身贡献 0**，24 次减少来自 40 的批写预算）；`README` R-16 |
| 2026-12-09 | **门禁红清理（同一晚）**：删掉两个"空悬"入口 —— `stfs_st_reqmerge_get`（本单加入，加入后全仓 0 消费者）与无站点写入口 `stfs_st_sector_write`（9 个写调用点已全改走 `_site`，它全仓 0 调用）。**不是放宽判据**：删的是没有落点的导出，判据本身没动 | **交付面收窄（删导出）**：都是包内头 `storage.h`，不是 `fs-api-design` 冻结面（grep 冻结面 0 命中）；`set` 与 `_site` 保留 | 本包 **1256 项 / 0 失败**（与删前同值）；`wired_consumer` 实测 **95/93 → 93/93**（基线棘轮不增） |
| ⚠️ 口径提示（同批） | 本条的"表面收窄"**目前不会让 `verify/header_surface.py` 的债务计数下降**：该工具的 `collect()` 用 `d.glob("*.h")` 把**包根下所有 `*.h`**都当公开头（`*_internal.h` 也在内），故挪进去的符号仍被当作"公开面"。全仓同型共 **119 个函数声明**（40 `meta_internal.h` 102 / 50 6 / 60 4 / 70 4 / 30 3）。⇒ 需把工具口径改成"排除 `*_internal.h`"（已报 Lead，属 `verify/` 共享设施改动，由 Lead 统一裁） | 待 Lead 裁 | — |
| 2026-12-16 | **几何与单位算术收成一处（新增 `stfs_geo.c/.h`）**：纯函数、freestanding、不依赖包 40 —— 簇/扇区/字节换算、簇数**策略上界**与**簇号宽度**（两件事，不许互推）、拒绝分类（OK/BAD_ARGS/NOT_FORMED/OVER_MAX_CLUSTERS/NOT_INTEGRAL）的**唯一实现点**。`build.py` 的 `sources` / `headers` / `uefi_sources` 增列该 TU（三个静态库产物各由 4 个目标文件变 5 个）。**本批只新增实现点**：`storage.c` 的既有调用与行为一字未改（收编既有调用点排在驱动接线之后，另批） | **交付面加性变更**（新增 TU + 公开头；既有结构/磁盘布局/行为零改动）⇒ 按 §5 属"必须重跑验收"，已跑 | 本包 **1567 项 / 0 失败**（原 1281，+286 = 新增 `test/test_geo.c`，其中 134 项是与驱动旧写法的等价性对照）；变异三处（ceil→floor / 上界差一 / 整除判据取反）分别红 **32 / 1 / 13** 项；`stfs_geo.c` 通过 freestanding 与 x86_64-uefi 交叉编译检查 |
| 2026-12-31 | **Step D0：可重入簇写/读（加性；W1B Step D 前置）**：`storage.h` 加性追加 `stfs_st_cluster_write_headed_ex`（`STFS_ST_REENT_HEADED_FRESH/EXISTING`）/ `stfs_st_cluster_read_ex` / `stfs_st_unwritten_consume_range`；旧入口/结构/盘格式/默认路径零改动。新入口只用调用方私有 scratch（≥cluster_size），不读写 `ctx->cluster_scratch` / `ctx->unwritten[]` / 写窗口 / `ctx->stats` / 全局诊断计数 / 坏道位图（不登记坏道），直接经 safepath 设备回调；`consume_range` 明示须在既有串行化（40 lib_lock）内调用，仅 commit/abort 清理预留簇标记用。 | **交付面加性变更**（新符号；默认路径与旧读数逐字不变）⇒ 按 §5 必须重跑验收，已跑 | 本包 **2091 项 / 0 失败**（基线 1929 + 新增 `test/test_reentrant.c` 162 项：新旧字节等价/共享状态零触碰/失败回收+重挂载/4 线程×64 并发 FRESH+EXISTING RMW/入口边界）；UEFI freestanding、POSIX 交叉链接、三平台多系统库全绿；§R-18 |

---

## 1. 冻结基准

| 项 | 值 |
| :--- | :--- |
| 实现仓提交 | **本文件所在提交**（由父仓 `stfs` 的子模块 gitlink `stoa-impl` 指向） |
| **规范锚点** | **tag [`v1.0.1`](https://github.com/arrow1031/stoa-api-design/releases/tag/v1.0.1)** —— `stoa-api-design@b6df004`（`STFS_API_VERSION "1.0.1"`、ABI 1.1）；v1 ABI 自该 tag 起冻结 |
| ABI 上游（子模块指针） | `fs-api-design@b6df004` = tag `v1.0.1` 所指提交 |
| 上游依赖（包 20） | `20-兼容层与安全路径` 的冻结面：`safepath.h`、`stfs_disk_layout.h`、`stfs_sp_get_safepath_v1()`、`stfs_sp_crc32c()`（其冻结记录见该包 `FREEZE.md`） |
| 磁盘格式版本 | `STFS_STORAGE_FORMAT_VERSION = 1`（本层的簇头与坏道位图；分区固定偏移仍由包 20 的 `STFS_DISK_FORMAT_VERSION = 2` 定义，v2 超级块/128 B 头，见 `20-兼容层与安全路径/stfs_disk_layout.h:54,88..91`）。★ B8（2026-10-07）把本层的 `STFS_STORAGE_FORMAT_VERSION` 由 **2 统一为 1**（人类裁定"未发布，不做多版本"；与 API 侧 `STFS_FORMAT_VERSION_STORAGE` 对齐，见 §8。注意这和包 20 的 1→2 是两件事——两者**各自独立演进**）。位图头部/分片尾部追加 `epoch` 的成因见 README R-8；不可信镜像由三重自描述判据识别后重建，不阻断挂载 |
| 规范依据 | meta 仓 `StFS开发包/30-存储抽象层/开发包.md`（AC-30.1 ~ AC-30.10） |
| 验收状态 | **AC-30.1 ~ AC-30.10 全部通过**（测试 781 项检查 / 0 失败，Windows 宿主） |
| 工具链 | Python ≥ 3.8；zig（本地实测 0.16.0） |
| 冻结范围 | `storage.c` / `storage_crc.c` / `storage_badsector.c` / `storage_smart.c`、`storage.h`、`stfs_storage_layout.h`、`test/` 的**行为与磁盘布局**；构建/核验脚本与 `verify/` 属共享设施（见第 5 节） |

---

## 2. 复现命令

```bash
git clone https://github.com/arrow1031/stoa-impl.git && cd stoa-impl
git submodule update --init                     # 取 stfs.h（指针即 ABI 版本钉）

export ZIG=<zig 可执行文件>                      # 或把 zig 放进 PATH
python 30-存储抽象层/build.py --clean            # 六阶段：编译/测试/UEFI/交叉链接/静态检查/双编译
python verify/run_all.py                        # 20 + 30 一起验
python 30-存储抽象层/verify_freeze.py            # 冻结前机械核验（需 meta 仓在场）
```

---

## 3. 冻结时的验证证据

| 验证 | 环境 | 结果 |
| :--- | :--- | :--- |
| 全量验收（六阶段 + **781** 项检查） | Windows / zig 0.16 | ✅ 通过 |
| 聚合验收（包 20 + 包 30 同跑） | Windows / zig 0.16 | ✅ 两个包全过 |
| **变异测试**（注入 11 处定向缺陷，确认对应 AC 变红） | Windows / zig 0.16 | ✅ **11/11 被抓到，0 漏**（明细见 README §七） |
| CI 全量验收（六阶段 + 本包 AC 测试） | ubuntu-latest / zig | ✅ **run #8 ~ #14 全绿**（#14 = `36a502a`，本包最后一次**代码**变更；其后仅文档改动） |
| UEFI freestanding 编译（4 个实现源） | `-target x86_64-uefi -ffreestanding` | ✅ 通过（B0 只读路径将来可复用） |
| 对侧平台交叉链接（Windows 宿主 → `x86_64-linux-gnu`） | 本机 | ✅ 通过 |
| 无动态分配（目标文件符号扫描，独立符号名匹配） | 本机 | ✅ 4 个实现目标文件无 `malloc`/`calloc`/`realloc`/`operator new` |
| 无断言（实现源码扫描，大小写敏感） | 本机 | ✅ 为空 |
| 头文件 C11 + C++17 双编译 | 本机 | ✅ 通过 |
| `verify_freeze.py` 机械核验 | 工作区 | ✅ 全过：格式常量 vs README、尺寸断言、分片记录锚定规范常量、AC 矩阵 10/10、无陈旧引用、指针一致 |

> 「独立符号名匹配」是对共享设施的一处修正：分配器扫描原先是裸子串匹配，而
> `reallocated_sectors`（`stfs_device_health_t` 的合法字段，S.M.A.R.T. 归一化必写）
> 含子串 `realloc`，会造成误报。现要求符号前后不是标识符字符，真实符号仍全部命中。

---

## 4. 已知边界与延后项（冻结不改，记录在案）

| 项 | 现状 | 归属 |
| :--- | :--- | :--- |
| **低优先事件登记** | `STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING = 10` 是低优先，L4 只收高优先事件 → 本层经宿主回调上报（README R-2，AC-30.7 正面钉住） | 包 `50`（事件队列）/ 全局裁定 |
| **S.M.A.R.T. 平台调用** | 由宿主胶水提供（ATA PASS THROUGH / SG_IO）；本层只归一化与判阈值 | 宿主 / 包 `A0` 视需要 |
| **簇号宽度** | 簇号是 `uint32`（`10-公共约定` §2）→ 超出该范围的卷返回 `STFS_ERR_NOT_SUPPORTED` | 格式 **v2** 议题 |
| **4Kn 媒体** | 本层以 512 B 扇区为单位换算；位图/簇头粒度与包 20 的事件区同属 v1 假设 | 格式 **v2** 议题 |
| **部分簇写的前提** | 目标簇必须校验有效（全 0 视为未写入可初始化）；非 0 且校验不符一律拒绝（README R-3） | 由包 `40`/`70` 保证"分配即初始化" |
| **位图缓存对齐** | `cache_memory` 必须 8 字节对齐（槽内存即盘上记录）；不足返回 `INVALID_ARG` | 调用方约定（README R-4） |
| **位图可信前提** | `bitmap_needs_rescan == 0` 才可据位图做分配决策；为 1 时须先跑完一轮 `stfs_st_bad_sector_scan()`（跑完自动清标志并同步头部） | 包 `70` 的分配路径（README R-8 / §四） |
| **位图代次（epoch）** | 分片镜像仅在 `epoch == 头部 epoch` 时被采信；整区重置时 epoch 递增，旧镜像自然作废（零额外内存） | 本包内部；跨挂载自洽 |
| 并发模型与锁粒度 | 未定义；本层按"单线程无锁"这一安全默认实现 | 全局裁定（`10-公共约定` §10） |
| 崩溃一致性分级保证 | 未定义；位图是派生数据，损坏即重建 | 全局裁定 |
| **混合加速（NAND 缓存 / SLC 缓存）** | **禁止**（做了要出事；人类裁定 2026-11-11）。本层只留恒"不可用"的探测点，**解冻前提不存在**（不是"等一期做完"） | 本包（只留桩，见 AC-30.9） |
| **SSD 优化层（含 S2 / discard / TRIM）** | **在范围内 · 优化项**（"优化后可用"）；未接 = 做了但没接上 ⇒ 必须修，**不是可排除** | 本包（30 层四入口）+ 驱动（caps/discard_sectors） |

> ⚠ **本表"簇号宽度"项已被批 B7 关闭（2026-10-26）**：簇号已是 `stfs_cluster_t`（u64），
> 16 TiB 上限拆除；下一个天花板是位图分片索引的 `uint32` 计数（≈8 PiB，见 §9 与 `README` §五末条）。
> 本行保留为冻结期记录，现行口径以 §9 为准。

---

## 5. 冻结后的变更策略

| 类别 | 例子 | 要求 |
| :--- | :--- | :--- |
| **允许**（不必重跑验收） | 文档措辞、注释、测试增强（不改行为）；`verify/` 共享设施与各包适配器的工程改动 | 直接提交 |
| **必须重跑验收并更新本记录** | `storage*.c`、`storage.h`、`stfs_storage_layout.h`、`test/` 的任何行为或布局改动 | `python verify/run_all.py` 全绿 + `verify_freeze.py` 全过 |
| **属"解冻"，须先裁定** | 簇头宽度/覆盖范围、位图记录布局与分片粒度、几何默认值、磁盘格式 v2、簇号宽度 | 先在 meta 仓或 API 仓补规范，再动代码 |

> 构建与核验脚本（`build.py` / `verify_freeze.py` / `verify/stfs_pkg.py`）**不在冻结对象内**：
> 它们是全仓共享的工程设施，会随后续动作演进（包 30 已为其新增 `includes` / `link_only` 两个
> 声明字段）。约束只有一条——设施改动后必须继续让本包同一批 `AC-*` 全绿，否则视为破坏冻结。

**下游使用约定**：

1. 需要簇读写/校验和/坏道位图/设备健康时，**经 `storage.h` 的接口**使用本层，
   不要绕过它直接调 L4 扇区 IO——那会丢掉簇头校验与坏道登记。
2. 卷级簇空间几何由调用方（包 `40` 读总账后）给出；`stfs_st_geometry_default()` 仅是引导默认。
3. 空闲空间水位由分配器（包 `70`）经 `stfs_st_space_set_used()` 回报；
   分配前用 `stfs_st_space_check()` 过闸门（`INV-8`）。
4. 分区固定偏移常量引用包 20 的 `stfs_disk_layout.h`；本层的簇头与位图布局引用
   `stfs_storage_layout.h`。**两者都不得自建副本。**

---

## 6. 尾巴流 `W1`/`W2` 的 30 侧：两条**加性**公开面（只追加）

> 两条都是"**该做没做**"的闭合，按 `COORDINATION.md` §5.9 **先判归属、再判实现**。
> **首次冻结事实（§0~§5）一字未改**；既有入口的签名与语义**零改动**。

### 6.1 加了什么

| 新增面 | 位置 | 归属依据 |
| :--- | :--- | :--- |
| `stfs_st_cluster_is_bad(handle, cluster, *out_bad)` | `storage.h` §10 + `storage_badsector.c` | **W1 的输入侧**：坏道位图的唯一所有者是 30（`stfs_storage_layout.h:100-108`："1 位 = 1 个 512 B 扇区……坏道是介质级事实"），**簇 → LBA 的换算是本包权责**（`stfs_st_cluster_lba`，§15）⇒ 上层（50/70/40）用本入口，**不得自行换算** |
| `stfs_st_zone_t` + `STFS_STORAGE_ZONE_{MIN_COUNT,MAX,DEFAULT_COUNT}` | `stfs_storage_layout.h` §5 | **W2 的划分所有权**：设计稿 `:251-252` / `:443-445` 要求"外/中/内圈分布 + 按物理区域分片扫描"却**没有指派实现者**；50 的 `journal.h:685-686` 明写"本包不发明第二份区域划分" ⇒ 归持有**几何、簇 ↔ LBA 换算与设备自述**权责的 30（§5.9 判据 3） |
| `stfs_st_zone_plan(geometry, zone_count, out_zones, capacity, *out_count)` | `storage.h` §2 + `storage.c` | 划分**规则**（而不是数据）：等簇数切分（余数进前面的区，边界落在簇边界上；区在簇空间里连续、互不重叠、恰好覆盖数据区）；**区数由调用方给**（`STFS_STORAGE_ZONE_DEFAULT_COUNT = 3` ↔ 设计稿的外/中/内三档） |

### 6.2 划分的两条**硬判据**（"区域边界不得被当成可写区域"）

1. **几何段必须整段避开冻结元数据区**：兼容区 / 主总账 / 引导表 / 事件区 / 借用区
   （`start < 67393`）与副总账（含其引导表与两侧隔离带）——任一段压住即返回
   `STFS_ERR_INVALID_ARG`，**不返回"差不多"的划分**；
2. **段间重叠**同样返回 `STFS_ERR_INVALID_ARG`（否则簇空间会重复计数）。

⇒ 区是**簇空间**的连续区间，而元数据**不在簇空间里**，故"外/中/内圈"的边界**天然不会**
落在元数据上；多段几何下"一片跨段接缝"对应的介质空洞正是副总账所在区段。

### 6.3 验证证据（本批实测）

| 面 | 结论 |
| :--- | :--- |
| 包内六阶段 | ✅ **834 项检查 / 0 失败**（改动前 **781** ⇒ 净增 53：新增用例「盘面区域划分（W2）+ 簇级坏道查询（W1 输入侧）」） |
| 用例内含的判据 | 等分与余数、连续覆盖、上限档（8 片）、入参纪律（空指针 / 区数 0 与越界 / 容量不足 / 簇数 < 区数 ⇒ `NO_SPACE`）、**负对照三条**（段压 LBA 0 / 段压副总账 / 段重叠 ⇒ `INVALID_ARG` 且不回填片数） |
| `STFS_ST_OPEN_NO_BITMAP` 与**位图未装载** | ✅ 查询一律 `STFS_ERR_NOT_SUPPORTED` 且输出归零（**不猜、不把"不可用"当"不坏"**）；登记类操作同口径（`storage.h:64` 的语义被机器钉住） |
| `verify/header_coexist.py` | ✅ 单包基线失败 **0**、两两共存失败 **0** 对、API 符号遮蔽 **0** 处（公开头新增的 `stfs_st_zone_*` / `STFS_STORAGE_ZONE_*` 未侵犯 API 词汇表） |
| `verify/check_deps.py` / `quality_scan.py` | ✅ A~F PASS（F 段本包零重写提示）/ PASS |
| 真机（`verify/vm_smoke.py`） | ✅ **290 项 / 0 失败**：真几何上三档划分 `sum_clusters == total_clusters == 23878`、`segments=2`、`first_lba == data_start == 67393`；几何压住元数据 ⇒ `INVALID_ARG(-20)`；**只要前面的故障注入真的读过并失败**，簇级查询就报 `bad=1`（簇 1024），从未触达的簇 4096 报 `bad=0` |

### 6.4 负对照（**真的红了**的那一次）

在**同一棵交付树**内临时把几何判据改成 `&& 0`（放行压住元数据的段），其它一字不动，
`python 30-存储抽象层/build.py` 当场红在**目标断言**上：

```
FAIL ...\30-存储抽象层\test\test_main.c:1513: stfs_st_zone_plan(&bad, 3u, z, 8u, &n) == STFS_ERR_INVALID_ARG
FAIL ...\30-存储抽象层\test\test_main.c:1514: n == 0u
[ FAIL ] 盘面区域划分（W2）+ 簇级坏道查询（W1 输入侧）  (51 项检查, 有失败)
通过 832 项，失败 2 项
```

随后立刻还原（与备份**逐字节相同**，`Get-FileHash` 相等），复跑 **834/0 全绿**。
⇒ 该判据**有牙**，且交付面最终状态干净（见汇报 §7 的点名）。

---

## 7. 只读挂载下的位图淘汰：**无写权限 ≠ 位图不可信**（② 面，只追加）

> **首次冻结事实（§0~§6）一字未改**，仍是对比基准。
> 本节的改动**不涉及磁盘格式**：`STFS_STORAGE_FORMAT_VERSION` 在本节当时仍为 `2`
> （**⚠ 批 B8 后已统一为 `1`，见 §8**），`stfs_storage_layout.h`
> 零改动，盘上记录逐字节同构；旧卷照旧可读。
> 性质：**闭合一条被显式授权的功能降级**（调用方侧表现为"整卷坏道判据查不到"）。

### 7.1 改了什么

| 面 | 位置 | 改动 |
| :--- | :--- | :--- |
| 淘汰语义 | `storage_badsector.c` `st_slot_alloc()`（`:108-166`） | 淘汰脏槽时若落盘被拒，**先快照**本次挂载的写权限（`read_only`/`write_protected`）；**仅当挂载已声明无写权限**时照常淘汰该脏槽（不再把 `STFS_ERR_READ_ONLY` / `STFS_ERR_DEVICE_WRITE_PROTECTED` 抛给调用方）。其余任何落盘失败（超时 / CRC / 一般设备错误 / 以及"挂载自认可写但介质真的写不动"）**一律原样向外传播** |
| 可见计数 | `storage.h` `stfs_st_stats_t` 尾部**加性**新增 `bitmap_evict_unpersisted` | 记录"因无写权限而未落盘、但仍被淘汰"的脏槽次数；同时置 `ctx->bitmap_needs_rescan = 1u`，让"本次事实未经持久化"可追溯 |

**为什么快照而不是"按返回码判断"**：`st_slot_persist` 失败自身可能把 `ctx->write_protected` 粘住
（设备拒绝写 → L4 记住事实，见 `AC-30.10` 的 (C) 段）。若在失败**之后**才读该标志，就会把
"本次真的新登记了坏道、可是写不动"也误判成"挂载本来就不许写"，从而**把真实的落盘失败吞掉**——
那才是真正的功能降级。故快照必须在 `st_slot_persist` **之前**取。

### 7.2 判据（why）

位图是**派生数据，不是权威**（`README` §R-8、`stfs_storage_layout.h`）。只读挂载下：

1. 本会话内**不可能新登记坏道**——`stfs_st_bitmap_mark()` 一进门就被写权限闸门挡住
   （`storage_badsector.c` mark 处的 `AC-30.10` 检查，`read_only`/`write_protected` ⇒ 直接返回）；
2. 因此缓存里的脏槽**只可能**来自 `st_shard_load()` 的"盘上镜像不可信 ⇒ 按空片重建"分支，
   它代表的事实恰恰是"**没有已知坏道**"，与"淘汰后丢掉它"完全等价。

⇒ 此时把 `STFS_ERR_READ_ONLY` 抛回调用方，等于把"**介质不许写**"说成"**位图不可信**"：
调用方只能看到"查不到任何簇是否坏"（不可判定）。这是 `R2`"未知不得当好"的**对偶面**——
**已知为无**同样不得被降级成"不可判定"。故按 §7.1 收口，并把"未经持久化"用计数与
`needs_rescan` 如实暴露给人。

### 7.3 验证证据（本批实测）

| 面 | 结论 |
| :--- | :--- |
| 包内六阶段 | ✅ **989 项检查 / 0 失败**（改动前 **947** ⇒ 净增 42：新增用例「淘汰脏片时的写权限边界（只读容错 + 真错必报）」） |
| 新用例两侧 | ✅ 正向：只读挂载 + 盘上位图无效时，第 `slot_count+1` 片装载仍 `STFS_OK/bad=0`，`bitmap_evict_unpersisted > 0`、`bitmap_persists == 0`、`needs_rescan != 0`，簇级查询 `stfs_st_cluster_is_bad()` 亦 `OK`；反面：可写挂载 + 介质写超时（**非**写权限类）⇒ 同一淘汰路径 `STFS_ERR_TIMEOUT` 抛出、计数不增长、`write_protected` 未被粘住 |
| `verify_freeze.py` | ✅ 六节全通过（格式常量 15 项、结构尺寸 3 项、尺寸锚定、AC 矩阵 `[x]`、陈旧引用 0、gitlink 一致） |
| 冻结面 | 磁盘格式 **零改动**（`STFS_STORAGE_FORMAT_VERSION` 本节未动，当时为 2；**⚠ 批 B8 后统一为 `1`，见 §8**）；既有公开函数签名与返回码语义**零改动**（新增仅 `stfs_st_stats_t` 尾部字段与行为收口） |

### 7.4 负对照（**双向都真的红了**的那一次）

在同一棵交付树内，只把 §7.1 的写权限快照换成常量，其它一字不动：

```
=== MUT TOLERATE_ALL(=吞掉所有落盘失败)  build_rc=0  test_rc=1
[ RUN  ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）
    FAIL ...\30-存储抽象层\test\test_main.c:1392: stfs_st_is_bad_sector(..., &isbad) == STFS_ERR_TIMEOUT
    FAIL ...\30-存储抽象层\test\test_main.c:1393: fx->ctx.stats.bitmap_evict_unpersisted == evicted_before
[ FAIL ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）  (40 项检查, 有失败)
通过 987 项，失败 2 项
=== MUT TOLERATE_NONE(=退回原降级行为)  build_rc=0  test_rc=1
    FAIL ...\30-存储抽象层\test\test_main.c:1364: stfs_st_is_bad_sector(..., &isbad) == STFS_OK
    FAIL ...\30-存储抽象层\test\test_main.c:1367: fx->ctx.stats.bitmap_evict_unpersisted > 0u
    FAIL ...\30-存储抽象层\test\test_main.c:1371: stfs_st_cluster_is_bad(fx->h, 1u, &isbad) == STFS_OK
[ FAIL ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）  (38 项检查, 有失败)
通过 985 项，失败 4 项
restored sha256 = aa08334cb4d13132dab81ebd19aeea1ac528dd77ac4fee448cd7416a8a5c988f
restore_exact = True
=== MUT RESTORED  build_rc=0  test_rc=0
[  OK  ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）  (42 项检查)
通过 989 项，失败 0 项
```

⇒ 该判据**双向有牙**（恒真红在反面控制、恒假红在正向），随后立刻还原
（`sha256 = aa08334c…c988f` 与改动前**逐字节相同**），复跑 **989/0 全绿**。

---

### 7.5 负对照的**独立复核**（本轮实测，只追加）

> **§0~§7.4 一字未改**，本节只记录"同一判据被**另一次独立实现**重放"的结果。
> 起因：§7.4 那次是批内临时 harness 跑的、脚本没留档；而 `30/mutate.py` 的 `MUTATIONS` 里
> **没有**写权限快照这一条（`grep no_write_perm|TOLERATE|storage_badsector` 零命中）。
> 故本轮另写一份 harness（`item3-mut.py`，**落在实现仓之外**、不进交付面、不进扫描清单），
> 从**字节层**重放同样两条定向变异。

复核方法（与 §7.4 同构，逐点对齐）：

1. 先核对基线：`storage_badsector.c` 的 sha256 必须**恰为** `aa08334c…c988f`，否则拒跑；
2. 锚点用**字节正则**定位，且要求命中**恰 1 次**、与 §7.1 快照逐字节一致（只换常量，不动换行 ⇒
   行尾 LF/CRLF 都被原样保住）：
   * `TOLERATE_ALL` = `(…) ? 1u : 0u` → `(…) ? 1u : 1u`（恒吞所有落盘失败）
   * `TOLERATE_NONE` = `(…) ? 1u : 0u` → `(…) ? 0u : 0u`（恒按原降级行为向外传播）
3. `build_rc` = `python 30-存储抽象层/build.py --skip-tests`（六阶段除"跑测试"外**全做**）；
   `test_rc` = 直接跑 `build/stfs_ac30_test.exe` 抓输出（`build.py` 的 `[3/6]` 即同一条命令）；
4. `finally` 无条件还原，还原后核对 sha256，并复跑**全量** `build.py` 确认全绿。

本轮实测输出（`FAIL` 行的**绝对路径前缀**为可读性折叠成 `...\`，其余逐字符照抄；
两条变异各自的 `build_rc`/`test_rc` 均为实测）：

```
基线 sha256 = aa08334cb4d13132dab81ebd19aeea1ac528dd77ac4fee448cd7416a8a5c988f
锚点命中 = 1（须为 1，且与 §7.1 快照逐字节一致）
====================================================================
=== MUT TOLERATE_ALL(=吞掉所有落盘失败)
     变异后 sha256 = 097fbde1b4c1b14fe6700857daf5d8a93d50a6047d7dae8a371541cd1055d11c
build_rc=0
test_rc=1
    [ RUN  ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）
        FAIL ...\30-存储抽象层\test\test_main.c:1392: stfs_st_is_bad_sector(fx->h, (uint64_t)fx->ctx.slot_count * STFS_STORAGE_BITMAP_COVER_SECTORS + 3u, &isbad) == STFS_ERR_TIMEOUT
        FAIL ...\30-存储抽象层\test\test_main.c:1393: fx->ctx.stats.bitmap_evict_unpersisted == evicted_before
    [ FAIL ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）  (40 项检查, 有失败)
    通过 987 项，失败 2 项
====================================================================
=== MUT TOLERATE_NONE(=退回原降级行为)
     变异后 sha256 = b837b2c1874821bf7db611d974a80a9f158da5706537e0c34db0af0faf625beb
build_rc=0
test_rc=1
    [ RUN  ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）
        FAIL ...\30-存储抽象层\test\test_main.c:1364: stfs_st_is_bad_sector(fx->h, (uint64_t)shard * STFS_STORAGE_BITMAP_COVER_SECTORS + 3u, &isbad) == STFS_OK
        FAIL ...\30-存储抽象层\test\test_main.c:1364: stfs_st_is_bad_sector(fx->h, (uint64_t)shard * STFS_STORAGE_BITMAP_COVER_SECTORS + 3u, &isbad) == STFS_OK
        FAIL ...\30-存储抽象层\test\test_main.c:1367: fx->ctx.stats.bitmap_evict_unpersisted > 0u
        FAIL ...\30-存储抽象层\test\test_main.c:1371: stfs_st_cluster_is_bad(fx->h, 1u, &isbad) == STFS_OK
    [ FAIL ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）  (38 项检查, 有失败)
    通过 985 项，失败 4 项
====================================================================
restored sha256 = aa08334cb4d13132dab81ebd19aeea1ac528dd77ac4fee448cd7416a8a5c988f
restore_exact = True
=== MUT RESTORED  build_rc=0  test_rc=0
    [ RUN  ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）
    [  OK  ] 淘汰脏片时的写权限边界（只读容错 + 真错必报）  (42 项检查)
    通过 989 项，失败 0 项
```

与 §7.4 的逐项对齐（**独立实现、同样数字**）：

| 项 | §7.4 记录 | 本轮独立复核 | 对齐 |
| :--- | :--- | :--- | :--- |
| `TOLERATE_ALL` 变红 | 987 通过 / **2 失败**，该用例 40 项检查 | 987 / **2**，40 项检查 | ✅ |
| `TOLERATE_ALL` 点名行 | `test_main.c:1392`（`== STFS_ERR_TIMEOUT`）、`:1393`（`bitmap_evict_unpersisted == evicted_before`） | 同两行、同表达式 | ✅ |
| `TOLERATE_NONE` 变红 | 985 通过 / **4 失败**，该用例 38 项检查 | 985 / **4**，38 项检查 | ✅ |
| `TOLERATE_NONE` 点名行 | `:1364`（`== STFS_OK`）、`:1367`（`> 0u`）、`:1371`（`cluster_is_bad == STFS_OK`） | 同三行、同表达式 | ✅ |
| 还原 | `sha256 = aa08334c…c988f`，`restore_exact = True` | 同值，`True` | ✅ |
| 还原后复跑 | 该用例 `[  OK  ] … (42 项检查)`、989/0 全绿 | 同 | ✅ |

**一处如实说明（只是明细行的呈现差异，不是事实差异）**：`TOLERATE_NONE` 下本轮打出了 **4 条**
`FAIL` 明细，其中 `test_main.c:1364` 出现**两次**——(A) 段那个装载循环跑 `slot_count+2` 次，
第 `slot_count+1` 次装载是**必然淘汰**那一次，于是同一个 `CHECK` 在同一用例里第二次失败；
§7.4 的日志把这条重复行只留了一次。两侧的**失败总数（4）与用例检查数（38）完全一致**，
判据本身与结论不受影响。

⇒ 结论：§7.1 的写权限快照**双向有牙**这一事实，由一份**独立于 `30/mutate.py` 的实现**再次
实测复现（恒真红在反面控制、恒假红在正向）；还原后交付面 sha256 与改动前**逐字节相同**，
全量 `build.py` 复跑 **989/0 全绿**。本节只追加，未改动上面任何一行。

---

## 8. 批 B8：「格式版本统一为 1」（只追加）

> **§0~§7 一字未改**，仍是对比基准（§7 等处出现的 `STFS_STORAGE_FORMAT_VERSION = 2` 为历史留痕，
> **现行值以本节为准**）。
> 性质：**统一版本号取值**，不是"加一层兼容"，也不是"为旧镜像保留只读面"。
> 裁定：人类口令「**完整统一放宽，避免多格式混淆**」（2026-10-07）；API 侧同一裁定已落地 ——
> `fs-api-design` 提交 `9bd1df2`「格式版本统一为 1（人类裁定：**未发布，不做多版本**）」：
> `stfs.h` `STFS_FORMAT_VERSION_STORAGE 2u → 1u`、`index.d.ts` 同步、
> `verify/consistency_check.py` 判据随之 2u → 1u（183 项 exit 0）。

### 8.1 本包唯一形变点

| 面 | 唯一实现点 | 旧 → 新 |
| :--- | :--- | :--- |
| 本层盘上格式版本 | `stfs_storage_layout.h:55` `STFS_STORAGE_FORMAT_VERSION` | `2u` → **`1u`** |

配套（**只改"期望值/口径"，零判据结构变更**）：

| 处 | 旧 → 新 | 作用 |
| :--- | :--- | :--- |
| `build.py:62` `format_constants[STFS_STORAGE_FORMAT_VERSION]` | `"2"` → **`"1"`** | 冻结期"格式常量"机器判据的**期望值**（否则与头不符即红） |
| `README.md:98`、`:142` | 2 → **1** | 文档口径 |
| `test/test_main.c:597` 负向对照材料 | `1u` → **`2u`** | AC-30.4 子例 (3) 的**输入取值**：原用「版本=1（当时的旧值）」造不可信头部；统一后 1 已是**现行值**，旧值变成 2，故把对照材料换成 `2u`（判据 `:609`~`:611`「重建 + `needs_rescan=1`、不阻断挂载」**一字未改**，只换输入取值；牙齿未松） |
| `test/test_main.c:597` 负向对照材料 | `1u` → **`2u`** | AC-30.4 子例 (3) 的**输入取值**：原用「版本=1（当时的旧值）」造不可信头部；统一后 1 已是**现行值**，旧值变成 2，故把对照材料换成 `2u`（判据 `:609`~`:611`「重建 + `needs_rescan=1`、不阻断挂载」**一字未改**，只换输入取值；牙齿未松） |
| 本节表头 `:48` 与 §7 `:187` / `:224` | 加 ⚠ 指向本节 | 历史留痕不再冒充现行值 |

**盘上布局零改动**：`storage_badsector.c` 的写入/读取代码**一字未改**（无宽度变化、无字段增删）；
`build.py` 的 `struct_sizes` 三项（簇头 8 / 位图头部 72 / 位图分片 1024）**未变**；`epoch` 字段仍在。

### 8.2 为什么统一**不会**制造"旧镜像被静默误读"

版本判据之外，位图头部本来就有**三重自描述判据**（`storage_badsector.c:337`~`:346`），
任一成立即判"镜像不可信" ⇒ **重建**（派生数据，置 `needs_rescan`，不阻断挂载）：

| 判据 | 位置 | 对本树早期 `version=2` 镜像 | 对更早的无 `epoch` 镜像 |
| :--- | :--- | :--- | :--- |
| `hdr.struct_size != sizeof(hdr)` | `:339` | 结构同构 ⇒ 不拦 | **拦**（旧头部更短） |
| `hdr.epoch == 0u` | `:341` | 不拦（`epoch` 非 0） | **拦**（该字段缺 / 为 0） |
| 头部 CRC32C 不符 | `:346` | 不拦 | **拦** |
| `hdr.version != STFS_STORAGE_FORMAT_VERSION` | `:340` | **拦**（2 ≠ 1） | 不拦（旧值本就是 1） |

⇒ 两个方向的旧镜像都走"**重建**"这条路，**没有**"按新格式误读旧字节"的通路。
`version` 由 2 回到 1 后，"识别不可信镜像"改由上述三重自描述判据承担 —— 这是**更强**的口径，
与包 40 批 B7/B8 的"宽度/字段不靠版本号表达，靠结构自述"同一口径（`40-元数据引擎/FREEZE.md` §8）。

### 8.3 未做 / 如实登记

1. **没有**任何"旧卷只读面"或版本判别分支（人类裁定明文：单一格式、无兼容层）。
2. **未**改 `stfs_storage_bitmap_header_t` / `stfs_storage_bitmap_shard_t` 的任何字段与尺寸
   ⇒ 分片镜像的信任链（`shard.epoch == hdr.epoch`）逻辑零改动。
3. 冻结留痕：本节只追加，未改动 §0~§7 任何一行（`git diff` 可证：本节之外只有 §8.1 表列的四
   处口径更新；其中 `test/test_main.c` 只换负向对照的**输入取值**，判据结构未动）。

## 9. B7：u32 簇号天花板拆除（16 TiB）+ 哨兵随类型 + **8 PiB 分片索引是下一个天花板**

> 登记缘由：本包承载"簇 ↔ 字节"换算与几何推导，是地址宽度迁移里唯一会出现
> `× cluster_size`、天花板常量的地方。B7 拆掉了 u32 天花板，冻结面必须写清"拆到哪、
> 下一个天花板在哪、为什么"，否则下一个人会在 8 PiB 处撞上同一个坑。

### 9.1 拆掉了什么

| 项 | 旧 | 新 |
| :--- | :--- | :--- |
| 簇号宽度 | `uint32_t`（4 GiB 簇数 × 簇尺寸 = 16 TiB 上限） | `stfs_cluster_t`（u64） |
| 天花板来源 | 簇号类型本身 | **不再由簇号宽度给出**；见 9.2 |
| 哨兵 | `0xFFFFFFFF` 魔数（隐含"宽度=32"） | **随类型**的 `STFS_ST_CLUSTER_NONE`（类型化，宽度变了它也变） |
| 回绕判定 | `storage.c:566` 按 u32 回绕 | 改 **u64 回绕**语义（真回绕才判，不再被宽度误判） |

### 9.2 下一个天花板：**8 PiB 分片索引**（如实写在这里，不藏着）

簇号宽化之后，容量上限不再由"簇号能表示多少"决定，而由**分片索引**的条目数决定：
分片索引按当前布局能寻址到约 **8 PiB**。也就是说：

* 16 TiB 这道墙已经**拆掉**；
* 但 8 PiB 是**真实存在的下一道墙**，而且它不在簇号位宽里 —— 改簇号再宽也没用；
* 到那一步需要的是分片索引本身换结构（条目数/层级），那是另一次格式变更，必须单独登记。

### 9.3 为什么哨兵要"随类型"而不是保持魔数

魔数 `0xFFFFFFFF` 在 u32 下是"最大值"，宽化到 u64 之后它变成一个**合法的小簇号**（4294967295），
于是"未分配"会被读成"某个真实簇"。这类错误不会崩，只会静默改错地方 —— 比崩更难查。
所以哨兵必须是**类型化常量**：它的值随 `stfs_cluster_t` 走，永远不等于任何可分配簇号。

### 9.4 门禁

* `python 30-存储抽象层/verify_freeze.py` 绿；
* `python verify/width_audit.py` 产品面 0 红；
* `python verify/gate_all.py` ② 段包含上述两项。
