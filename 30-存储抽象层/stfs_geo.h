/*
 * stfs_geo.h — 几何与单位算术：**唯一实现点**（纯函数、无 IO、无 libc、不依赖包 40）
 * ============================================================================
 *
 * 归属：开发包 `30-存储抽象层`。归属理由：簇 ↔ 扇区 ↔ 字节的换算、簇号宽度与簇数上界
 *   本来就属于「持有几何、簇 ↔ LBA 换算与设备自述权责」的这一层（见 `storage.h` §2 与
 *   `COORDINATION.md` §5.9 判据 3）。本文件只是把这层里**散落成多处副本的那部分算术**
 *   收成一个可被别处（Windows / Linux / UEFI / tools）直接复用的纯函数面。
 *
 * 为什么必须有它（2026-12-16 人类裁定：「事实归库，算数也尽可能归库」）
 * ---------------------------------------------------------------------------
 *   2026-12-15/16 一晚上四个驱动 bug，全部是同一形状：**驱动自己复述了别处的事实**
 *     · `struct_size` 精确相等（版本协商写成了精确匹配）
 *     · `SL_*` 位定义（内核头里没有，驱动抄了一遍）
 *     · `Length` 形状（指针还是值）
 *     · 簇号宽度与簇数上界混为一谈（`0xFFFFFFFF` 既是「保守上界」又被当成「宽度」的推论）
 *   事实（常量）抄错通常一眼能看出来；**算术抄错只会在很远的地方以「差一簇」出现**
 *   （跨页 / 跨簇 / 末块），而同一份卷一换载体（Windows 的 `/512`、Linux 的 `>>9`、
 *   EFI 的扇区常量、tools 里的 `4096`）就能长得各不相同。所以本模块收的不只是常量，
 *   更是**换算规则本身**（含 ceil/floor 的选择与拒绝理由）。
 *
 * 口径（三条，缺一条都不算「归库」）
 * ---------------------------------------------------------------------------
 *   ① **事实 A（单位）**：`1 扇区 = 512 B`、`1 簇 = 扇区 × sectors_per_cluster`、
 *      `簇载荷 = 簇大小 − 8 B`、簇大小三档（4096 / 16384 / 65536）。
 *   ② **事实 B（宽度与上界是两件事）**：簇号宽度是**类型事实**（`stfs_cluster_t`，8 B）；
 *      可接受的簇数是**策略值**（`stfs_geo_max_clusters()`）。二者不得互相推导 ——
 *      今晚的 bug 正是「拿宽度当上界」。
 *   ③ **事实 C（换算规则）**：字节 ↔ 簇 ↔ 扇区，每一处都写明**取整方向**：
 *      · 用户数据（文件字节，簇内可用空间 = 载荷）向上取整（末块不足一簇也算一簇）；
 *      · 介质容量（段扇区数）向下取整（余量留作对齐带，`storage.c` 既有口径）；
 *      · 地址换算（字节 ↔ 扇区）**必须整除**，余数不是「四舍五入」，是「这个数不可表示」。
 *
 * 明确**不在**本模块的东西
 * ---------------------------------------------------------------------------
 *   · **页大小（PAGE_SIZE）不是 StFS 的事实**：它是宿主 OS 的页大小（x86 4 KiB，
 *     ARM64 常见 16 KiB，大页另有档位）。把它写成库常量，就是把「系统的形状」当成
 *     「我们的形状」—— 正是本次要根治的病。宿主缓冲/对齐需求留在各壳侧，由壳自己
 *     按它那台机器的页大小去满足。
 *   · 簇 → LBA 的分段映射（`stfs_st_cluster_lba`）依赖卷上下文（段表），不是纯函数；
 *     它留在 `storage.c`，但**它内部的单位换算已经全部走本模块**。
 *
 * 依赖纪律：本文件只 include `stfs.h`（`stfs_cluster_t` / `stfs_status_t`）与
 *   `stfs_storage_layout.h`（单位与簇档位常量的**唯一源**）。不 include 任何包内实现头，
 *   不调用 libc，不做 IO —— 因此可以被 UEFI 目标与未来的 Linux 内核薄层直接编译。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_GEO_H
#define STFS_GEO_H

#include "stfs.h"
#include "stfs_storage_layout.h"
/* `stfs_st_segment_t` 的唯一形状在 `storage.h`（几何类型归那一节）。本模块**不**另定义
 * 一个「段」结构 —— 两份形状就是两份事实。 */
#include "storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 拒绝分类（驱动过去只有 `return 1`）
 * ==========================================================================
 *
 * 为什么拒绝要分类：「算术失败」在四个壳侧会表现为完全不同的现象（挂载失败、
 * 扇区数不整、簇数溢出、几何未成形）。只有一个 `1` 时，现场只能靠猜 —— 2026-12-15
 * 的 0x3B（除零）就是这样被当成「写功能坏了」查了一晚上。
 *
 * 纪律：**本枚举不是 `stfs_status_t`**。它是算术层的诊断码，由调用方决定映射成
 * 自己的错误面（内核表成员直接回它，见契约 `geo_ops`）。
 */
/* 拒绝分类与取整档的**定义在契约**（`stfs.h` → `stfs_kernel_types.h`，因为它们要跨内核表边界）；
 * 本模块只用它们，不另写一份。下面三条断言把「实现假设的取值」钉在契约值上 ——
 * 谁改了契约而没改实现（或反过来），这里先红。 */
STFS_STATIC_ASSERT(STFS_GEO_OK == 0u && STFS_GEO_BAD_ARGS == 1u &&
                   STFS_GEO_NOT_FORMED == 2u && STFS_GEO_OVER_MAX_CLUSTERS == 3u &&
                   STFS_GEO_NOT_INTEGRAL == 4u,
                   "拒因分类的契约取值变了：stfs_geo 的实现分支必须逐条重看");
STFS_STATIC_ASSERT(STFS_GEO_ROUND_UP == 0u && STFS_GEO_ROUND_DOWN == 1u &&
                   STFS_GEO_ROUND_STRICT == 2u,
                   "取整档的契约取值变了：stfs_geo 的 ceil/floor 选择必须逐处重看");

/* ==========================================================================
 * 2. 事实 A：单位与簇档位（**唯一源** = `stfs_storage_layout.h`）
 * ==========================================================================
 *
 * 这些函数存在的意义不是「再包一层」，而是让别处**没有理由写裸数字**：
 * 壳侧要问单位就问这里，而不是抄一个 512 然后指望它永远不变。
 */

/* 逻辑扇区字节数（512）。盘上 LBA 一律以它为单位。 */
uint32_t stfs_geo_sector_bytes(void);

/* 簇头部字节数（8：CRC32C 4 B + 保留 4 B）。簇载荷 = 簇大小 − 它。 */
uint32_t stfs_geo_cluster_head_bytes(void);

/* 默认簇大小（4096）。仅在「调用方没给档位」时使用。 */
uint32_t stfs_geo_default_cluster_size(void);

/* 合法簇大小区间的两端（4096 / 65536）。 */
uint32_t stfs_geo_min_cluster_size(void);
uint32_t stfs_geo_max_cluster_size(void);

/* 合法几何最多几段（4）。 */
uint32_t stfs_geo_max_segments(void);

/* 簇大小是否落在 v1 的三档之一（4096 / 16384 / 65536）。1 = 合法，0 = 非法。
 * 返回 uint32_t（不是 int）：它要跨内核表边界，固定宽度才谈得上 ABI。 */
uint32_t stfs_geo_cluster_size_valid(uint32_t cluster_size);

/* 每簇扇区数（簇大小 / 512）。非法簇大小 ⇒ 0（**不是** 1：0 无法被当成合法值用）。 */
uint32_t stfs_geo_sectors_per_cluster(uint32_t cluster_size);

/* 簇载荷字节数（簇大小 − 8）。非法簇大小 ⇒ 0。 */
uint32_t stfs_geo_payload_bytes(uint32_t cluster_size);

/* ==========================================================================
 * 3. 事实 B：簇号宽度 vs 簇数上界（**两件事，不许互推**）
 * ==========================================================================
 *
 * 2026-12-15 的 bug：驱动把「分配器保守上界 `0xFFFFFFFF`」和「`stfs_cluster_t` 的宽度」
 * 写成了同一条推理（宽度 8 ⇒ 上界 2^32-1），于是库改宽度时驱动只能「静默按旧宽度截断」。
 * 正确形状：
 *   · 宽度是**类型事实**：`stfs_cluster_t` 8 B，机器判据是 `verify/width_audit.py`；
 *   · 上界是**策略值**：本层接受多大的卷（派生索引、暂存区、诊断计数都按它算）。
 * 两者各自可演进；宽度变了只需重新评估上界（见文件末尾的静态断言），而不是让上界跟着宽度跑。
 */

/* 策略上界的**值**（不是宽度；见下方解释）。放宏是为了让静态断言能钉住它。 */
#define STFS_GEO_MAX_CLUSTERS UINT64_C(0xFFFFFFFF)

/* 簇号类型宽度（字节）。等价于 `sizeof(stfs_cluster_t)` —— 但调用方不必知道那个类型。 */
uint32_t stfs_geo_cluster_width_bytes(void);

/* 一卷可接受的簇数**策略上界**（4294967295 = 2^32 − 1）。
 *
 * 取值理由（**是策略，不是宽度**）：本树所有簇级派生索引（位图分片号、分配器 4 bit/簇
 *   状态表的读取方、诊断计数）都按 32 位计数；超过这个簇数的卷即使簇号表达得下，
 *   派生数据也放不下。所以在这里**显式拒绝**（`STFS_GEO_OVER_MAX_CLUSTERS`），
 *   而不是在某个更远的循环里回绕。
 * 4 KiB 簇下 ≈ 16 TiB —— 这是本树当前接受的卷容量上限；要更大必须先宽化派生索引，
 *   那是另一批事（裁定 R3）。 */
uint64_t stfs_geo_max_clusters(void);

/* ==========================================================================
 * 4. 事实 C：换算规则（每一处都写明取整方向）
 * ==========================================================================
 */

/* 字节 → 簇（**用户数据口径**：簇内可用空间 = 载荷 = 簇大小 − 8）。
 *
 *   bytes = 0            ⇒ 0 簇（任何取整档）
 *   ROUND_UP             ⇒ ceil(bytes / 载荷)：文件末块不足一簇也算一簇
 *   ROUND_DOWN           ⇒ floor(bytes / 载荷)
 *   ROUND_STRICT         ⇒ 必须整除，否则 NOT_INTEGRAL
 *
 * 典型样本（4 KiB 簇，载荷 4088）：1 MiB ⇒ 257 簇；128 KiB ⇒ 33 簇。
 * `*out_clusters` 失败时**不写**（调用方不会拿到一个「看起来像结果」的 0）。 */
stfs_geo_reason_t stfs_geo_clusters_of_bytes(uint32_t cluster_size, uint64_t bytes,
                                             uint32_t round, uint64_t *out_clusters);

/* 介质字节 → 簇（**介质口径**：一簇占 `cluster_size` 字节，含簇头）。
 * 与 `clusters_of_bytes` 的差别就是「要不要减 8」—— 这正是最容易被复制错的一处。 */
stfs_geo_reason_t stfs_geo_clusters_of_span(uint32_t cluster_size, uint64_t bytes,
                                            uint32_t round, uint64_t *out_clusters);

/* 用户数据区间 → 首簇 + 簇数（**向上取整**：区间跨到哪一簇就算哪一簇）。
 *
 *   payload = 簇大小 − 8
 *   first   = offset / payload
 *   count   = ceil((offset % payload + length) / payload)
 *
 *   length == 0                      ⇒ BAD_ARGS（零长区间没有簇范围；
 *                                       返回 0 会让调用方把「什么都没做」当成「做完了」）
 *   offset + length − 1 溢出          ⇒ BAD_ARGS
 *   末簇号 ≥ stfs_geo_max_clusters()  ⇒ OVER_MAX_CLUSTERS
 */
stfs_geo_reason_t stfs_geo_cluster_span(uint32_t cluster_size, uint64_t offset,
                                        uint64_t length, uint64_t *out_first,
                                        uint64_t *out_count);

/* 几何段表 → 总簇数（**驱动过去那 14 行**：`clusters += segments[i].sectors / spc`）。
 *
 *   spc = 簇大小 / 512
 *   每段按 round 取整：DOWN = 余量留作对齐带（`stfs_st_geometry_default` 的口径，
 *   段起点各自对齐，段内余量不算簇）；UP = 保守上限；STRICT = 段扇区数必须是
 *   整簇，否则 NOT_INTEGRAL（用于校验外来几何是否成形）。
 *
 *   segment_count == 0 / segments == NULL ⇒ NOT_FORMED / BAD_ARGS
 *   segment_count > stfs_geo_max_segments() ⇒ BAD_ARGS
 *   簇大小非法 ⇒ NOT_FORMED
 *   总簇数 == 0 ⇒ NOT_FORMED（零簇几何 = 没成形）
 *   总簇数 > stfs_geo_max_clusters() ⇒ OVER_MAX_CLUSTERS
 */
stfs_geo_reason_t stfs_geo_clusters_from_segments(const stfs_st_segment_t *segments,
                                                  uint32_t segment_count,
                                                  uint32_t cluster_size,
                                                  uint32_t round,
                                                  uint64_t *out_clusters);

/* 扇区 → 字节（溢出 ⇒ BAD_ARGS）。 */
stfs_geo_reason_t stfs_geo_bytes_of_sectors(uint64_t sectors, uint64_t *out_bytes);

/* 字节 → 扇区（**必须整除**：余数非 0 ⇒ NOT_INTEGRAL，不做四舍五入也不夹取）。
 * 这条是 `off_bytes % 512 != 0 ⇒ 拒` 这类现场的唯一实现点。 */
stfs_geo_reason_t stfs_geo_sectors_of_bytes(uint64_t bytes, uint64_t *out_sectors);

/* 簇数 → 介质字节（一簇 `cluster_size`，溢出 ⇒ BAD_ARGS）。
 * 用于「已用容量」这类回填：Windows 的分配单元口径就是簇（含簇头），不是载荷。 */
stfs_geo_reason_t stfs_geo_bytes_of_clusters(uint32_t cluster_size, uint64_t clusters,
                                             uint64_t *out_bytes);

/* 分区相对 LBA → 磁盘 LBA（`part_base_lba + lba`；溢出 ⇒ BAD_ARGS）。
 * 为什么归库：分区基点是我们算出来的地址事实 —— 加法留在壳里就是第二份地址规则。 */
stfs_geo_reason_t stfs_geo_disk_lba(uint64_t part_base_lba, uint64_t lba,
                                    uint64_t *out_disk_lba);

/* [lba, lba+count) 是否落在 capacity 之内（1 = 在，0 = 越界/溢出）。
 * 为什么归库：这是「上下界比较」；`count > cap - lba` 这种写法四个壳各写一份，
 * 迟早有一份忘了溢出（lba > cap 时 `cap - lba` 会回绕成巨大值）。 */
uint32_t stfs_geo_sectors_fit(uint64_t lba, uint64_t count, uint64_t capacity);

/* 覆盖「顺序请求合并窗口」所需的**调用方簇工作区下界**（字节）。
 *
 * 为什么必须在库里：两个壳都写成 `cluster_size + 128 KiB`，而库要的是
 *   `cluster_size × (1 + ceil(窗口 / 载荷))`（载荷 = 簇大小 − 8）⇒ **每档都少 1 簇**：
 *   4096 ⇒ 库要 139,264 / 壳给 135,168；16384 ⇒ 163,840 / 147,456；65536 ⇒ 262,144 / 196,608。
 * 后果不是「差一点」而是**合并从来没启用过**（静默不生效，Windows 与 Linux 两侧同错）。
 * 唯一事实源是 30 的 `STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE`（本函数只做类型收口与拒绝分类），
 * 公式**不许**在壳里复制。 */
stfs_geo_reason_t stfs_geo_reqmerge_scratch_bytes(uint32_t cluster_size, uint64_t *out_bytes);

/* ==========================================================================
 * 5. 静态锁定
 * ==========================================================================
 */

/* 单位常量必须与 `stfs_storage_layout.h` 同源（别名而非复制）。 */
STFS_STATIC_ASSERT(STFS_ST_SECTOR_BYTES == 512u,
                   "逻辑扇区必须为 512 B（LBA 口径：盘上布局与 20/30 的冻结常量都以它为准）");
STFS_STATIC_ASSERT(STFS_STORAGE_CLUSTER_HEAD_BYTES == 8u,
                   "簇头部必须为 8 B（载荷 = 簇大小 − 8）");
STFS_STATIC_ASSERT(STFS_STORAGE_MAX_SEGMENTS <= 8u,
                   "几何段数上界必须是「小整数」：簇号换算按线性扫描实现");

/* **宽度与上界的唯一联系**：宽度一变，策略上界必须被重新评估（不自动跟着变）。 */
STFS_STATIC_ASSERT(sizeof(stfs_cluster_t) == 8,
                   "stfs_cluster_t 宽度变了：STFS_GEO_MAX_CLUSTERS 这条策略上界必须重新评估");
STFS_STATIC_ASSERT(STFS_GEO_MAX_CLUSTERS > 0u && STFS_GEO_MAX_CLUSTERS <= ~(uint64_t)0u,
                   "策略上界必须非 0 且装得进 64 位");

#ifdef __cplusplus
}
#endif

#endif /* STFS_GEO_H */
