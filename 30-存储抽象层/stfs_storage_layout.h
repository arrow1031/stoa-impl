/*
 * stfs_storage_layout.h — StFS 磁盘格式 v2：存储抽象层（包 30）追加的固定布局
 * ============================================================================
 *
 * 归属：开发包 `30-存储抽象层`。
 *
 * 地位说明：
 *   - 分区内的**固定偏移区**（兼容区 / 主总账 / 引导表 / 事件区 / 副总账）由
 *     包 20 的 `stfs_disk_layout.h` 定义并已冻结，本文件**不重复**、不改写它，
 *     只 include 引用其常量；
 *   - 本文件定义**包 30 职责范围内**的两样东西（设计稿 §二.2 / §十一.2）：
 *       1. **簇头部 CRC32C**：每簇开头 4 字节，覆盖该簇载荷；
 *       2. **分区级坏道位图**：分片式、带校验和、可重建的派生数据。
 *
 * 单位与端序
 * ---------------------------------------------------------------------------
 *   - LBA 一律为 512 字节扇区、相对**分区起始**（与包 20 一致）；
 *   - 簇号以簇为单位；簇大小由调用方几何给出（4096 / 16384 / 65536）；
 *   - 本文件所有磁盘结构按**小端**编码；运行期检查宿主端序，
 *     大端宿主返回 STFS_ERR_NOT_SUPPORTED，绝不静默错读。
 *
 * 设计出处
 * ---------------------------------------------------------------------------
 *   - 设计稿 §二.2：簇大小 4 KB（可 16/64 KB）；每簇头部带 CRC32C 校验和，
 *     CPU 计算，**存储层只搬簇、不解释**（INV-4）；
 *   - 设计稿 §十一.2：分区级坏道位图（分配器跳过）、写入触发修复、
 *     写入即修复；坏道位图是**派生数据**，损坏时重建，不让卷挂载失败。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_STORAGE_LAYOUT_H
#define STFS_STORAGE_LAYOUT_H

#include "stfs.h"
#include "stfs_disk_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 版本与基础常量
 * ========================================================================== */

/* 包 30 的格式版本。与包 20 的 STFS_DISK_FORMAT_VERSION 同属**盘上格式家族**。
 *
 * ★ 批 B8「格式版本统一为 1」（人类裁定：**未发布，不做多版本**，2026-10-07）：
 *   本常量由 `2u` 统一为 `1u`，与 API 侧 `fs-api-design/stfs.h` 的
 *   `STFS_FORMAT_VERSION_STORAGE = 1u` 对齐（同一裁定的上游提交 `9bd1df2`）。
 *   理由：StFS **从未发布**，盘上不存在"版本 2 的已发布镜像"；多版本号只会制造
 *   "同一格式多个版本"的混淆。宽度/字段变化**不靠**版本号表达（40 侧同一口径见
 *   `40-元数据引擎/FREEZE.md` §8）。
 *
 * 历史成因（字段仍在，见 README R-8）：位图头部与分片记录**尾部追加** `epoch`
 * 字段。原写法用"本次挂载是否重置过整区"这个**会话内**标志判断分片镜像是否可信，
 * 导致位图缓存淘汰后重新装载的分片被当成空片——刚登记过的坏道在同一挂载内会消失
 * （多分片登记 + 缓存淘汰才能暴露）。改为把"镜像属于哪一代位图"写进盘上记录后，
 * 可信性判断只依赖盘上事实，与会话状态无关。
 *
 * 统一为 1 **没有**制造"旧镜像被静默误读"的通路（三重自描述判据独立于版本号）：
 *   · 头部 `struct_size != sizeof(hdr)` ⇒ 拒（`storage_badsector.c:339`）；
 *   · `epoch == 0` ⇒ 拒（`:341`，更早的无 epoch 镜像该字段为 0）；
 *   · 头部 CRC32C 不符 ⇒ 拒（`:346`）。
 *   三者任一成立即按"镜像不可信"**重建**（派生数据，置 needs_rescan），不阻断挂载。
 *   反向：本树早期写出的 version=2 镜像 ⇒ 版本判据不符 ⇒ 同样重建（安全方向）。 */
#define STFS_STORAGE_FORMAT_VERSION 1u

/* 扇区字节数（LBA 口径）。
 * ★2026-12-16：**本包是这份格式事实的所有者**，契约（`stfs.h` 的 `STFS_SECTOR_BYTES`）是它的
 *   发布别名。原先驱动（`STFS_FS_SECTOR`）、20 包（`STFS_SP_SECTOR_SIZE`）各抄一份 —— 那两份
 *   现在都改成契约别名的形式，同一性由两端的静态断言钉住（本文件一条、05 的
 *   `test_kernel_types.c` 一条）；改口径只能从这里改，改完两边断言会一起红。
 *   为什么本包留字面量而不是反过来别名契约：本包是格式所有者（改它要走格式演进），
 *   而且 `verify_freeze.py` 的「磁盘格式常量 vs README」按字面量核对 —— 别名会让那条判据失真。 */
#define STFS_ST_SECTOR_BYTES 512u
STFS_STATIC_ASSERT(STFS_ST_SECTOR_BYTES == STFS_SECTOR_BYTES,
                   "30 的扇区字节数与契约 STFS_SECTOR_BYTES 不一致（改口径必须两边同改）");

/* ==========================================================================
 * 2. 簇头部与校验和（设计稿 §二.2）
 *
 *     簇 = [CRC32C 头部 8 B][簇载荷 cluster_size - 8 B]
 *            ↑ 存储层计算/验证，不解释载荷内容（INV-4）
 *
 * 取值理由（为什么是 8 B 而不是整扇区，也不是裸 4 B）：
 *   - "每簇头部带 CRC32C 校验和"的最小忠实落法：CRC32C 本体 4 B +
 *     4 B 保留位（v1 恒 0、读取时按"未知位忽略"跳过）；
 *   - 头部按 10-公共约定 §8 必须 `STFS_ALIGN8`，而 8 字节对齐的结构体
 *     sizeof 必为 8 的倍数——裸 4 B 结构体在这个约束下不成立，
 *     强行加 `#pragma pack` 会破坏"跨 ABI 边界一致"这条更重要的约定；
 *   - 头做成整扇区会白白吃掉 12.5% 的容量，8 B 只占 0.2%；
 *   - 载荷因此是 cluster_size - 8（4088 / 16376 / 65528），上层看到的
 *     **载荷空间是连续的**：字节偏移 N → 簇 N / payload、簇内 N % payload；
 *   - 上层（40/70）按簇号寻址，字节级偏移由本层换算，不受非 2 次幂载荷影响。
 *
 * CRC 语义：CRC32C（Castagnoli，反射 0x82F63B78，init/xor 0xFFFFFFFF），
 * 覆盖 [8, cluster_size) 的载荷，小端存放于 [0,4)。实现复用包 20 的
 * `stfs_sp_crc32c()`（其软件/硬件两条路径已由 AC-20.13 交叉验证），
 * **不在本包另写一份多项式**——两份实现是漂移的温床。
 *
 * 空簇（全 0）是**合法**的：CRC(全 0 载荷) = 0x00000000 之外的确定值，
 * 因此"未写过"的簇在 CRC32C 模式下会校验失败。这是刻意的——
 * 静默把全 0 当有效数据正是要防的事（见 AC-30.2 的语义）。
 * ========================================================================== */

#define STFS_STORAGE_CLUSTER_HEAD_BYTES 8u

/** 簇头部：4 B CRC32C + 4 B 保留（v1 恒 0）。 */
typedef struct stfs_storage_cluster_head {
    uint32_t crc32c;   /* 载荷 [8, cluster_size) 的 CRC32C，小端 */
    uint32_t flags;    /* v1 必须为 0；读取时**忽略**未知位（向前兼容） */
} STFS_ALIGN8 stfs_storage_cluster_head_t;

/** 簇载荷字节数（上层可见的数据宽度）。 */
#define STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(cluster_size) \
    ((cluster_size) - STFS_STORAGE_CLUSTER_HEAD_BYTES)

/* ==========================================================================
 * 3. 分区级坏道位图（分片式、带校验和、可重建）
 *
 * 粒度：**1 位 = 1 个 512 B 扇区**，置位 = 已知坏（或待处理）。
 *   理由：坏道是介质级事实，按扇区记录才不会丢失定位信息（`bad_sector_report`
 *   的入参就是 LBA + 扇数）；分配器按簇跳过时只需"本簇任一位置位"。
 *
 * 分片：每片覆盖 STFS_STORAGE_BITMAP_COVER_SECTORS 个介质扇区，占用
 * STFS_STORAGE_BITMAP_SHARD_SECTORS 个磁盘扇区。一片 = 一个
 * `BAD_SECTOR_SHARD` 责任主体（`a` = 分片号，`b` = 0）。
 *   分片的意义（开发包 30 关键设计点 2）：一片变更只递增该片世代号，
 *   只让该片的缓存失效，不会让整张位图的缓存全废。
 *
 * 位图区布局：
 *     [ 头部 1 扇区 ][ 分片 0 ][ 分片 1 ] ... （每分片 2 扇区 = 1024 B）
 *   头部与分片都带魔数与 CRC32C：**派生数据**，损坏时重建（清零重扫），
 *   绝不让卷挂载失败（AC-30.4）。
 *
 * 分片记录 = [头部 48 B][位数据 512 B][CRC32C 4 B][保留 460 B] = 1024 B。
 *   CRC 覆盖 [0, 560)（= 头部 48 + 位数据 512，即 crc32c 之前的所有字节）。
 *   位序：位 i（0..4095）↔ 介质扇区 shard*COVER + i，**字节内低位在前**。
 *   `epoch` 必须等于头部记录的 `epoch`，否则该片镜像属于上一代位图，按空片重建。
 * ========================================================================== */

/** 位图区头部魔数（"STFSBMP1" 小端）。 */
#define STFS_STORAGE_BITMAP_MAGIC UINT64_C(0x31504D4253465453)
/** 分片记录魔数（"STFSBMS1" 小端）。 */
#define STFS_STORAGE_BITMAP_SHARD_MAGIC UINT64_C(0x31534D4253465453)

/** 每分片覆盖的介质扇区数（4096 × 512 B = 2 MiB）。 */
#define STFS_STORAGE_BITMAP_COVER_SECTORS 4096u
/** 每分片的位数据字节数（4096 位）。 */
#define STFS_STORAGE_BITMAP_BITS_BYTES 512u
/** 每分片占用的磁盘扇区数。 */
#define STFS_STORAGE_BITMAP_SHARD_SECTORS 2u
/** 每分片记录的字节数（= 2 扇区，整块读写，不跨扇区撕裂）。 */
#define STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES 1024u
/** 位图区头部的扇区数。 */
#define STFS_STORAGE_BITMAP_HEADER_SECTORS 1u
/** 位图区最小扇区数（头 + 至少一片）。 */
#define STFS_STORAGE_BITMAP_MIN_SECTORS \
    (STFS_STORAGE_BITMAP_HEADER_SECTORS + STFS_STORAGE_BITMAP_SHARD_SECTORS)

/** 位图区头部，72 字节，占 1 个扇区（其余字节为 0）。 */
typedef struct stfs_storage_bitmap_header {
    uint64_t magic;              /* STFS_STORAGE_BITMAP_MAGIC */
    uint32_t struct_size;        /* = 72 */
    uint32_t version;            /* STFS_STORAGE_FORMAT_VERSION */
    uint64_t region_lba;         /* 位图区起始 LBA（自描述，供上层核对） */
    uint64_t covered_sectors;    /* 本次覆盖的介质扇区总数（≤ 分区容量） */
    uint32_t region_sectors;     /* 位图区扇区数 */
    uint32_t shard_count;        /* 分片总数 */
    uint32_t cover_sectors;      /* = STFS_STORAGE_BITMAP_COVER_SECTORS */
    uint32_t flags;              /* bit0 = 位图需要重扫（重建后置位） */
    uint64_t partition_sectors;  /* 被描述的分区总扇区数 */
    uint64_t epoch;              /* 本代位图的代次；分片必须与它一致才被采信 */
    uint32_t reserved0;          /* 必须为 0 */
    uint32_t crc32c;             /* 覆盖 [0, 68) */
} STFS_ALIGN8 stfs_storage_bitmap_header_t;

/** 位图头部 flags 位。 */
#define STFS_STORAGE_BITMAP_FLAG_NEEDS_RESCAN (1u << 0)

/** 坏道位图分片记录，1024 字节（= 2 扇区）。 */
typedef struct stfs_storage_bitmap_shard {
    uint64_t   magic;            /* STFS_STORAGE_BITMAP_SHARD_MAGIC */
    uint32_t   struct_size;      /* = 1024 */
    uint32_t   shard_index;      /* 分片号 = 责任主体 a */
    stfs_gen_t generation;       /* 本片世代号；**只在权威性变更时递增**，0 非法 */
    uint32_t   bad_count;        /* 已置位数（冗余核对项） */
    uint32_t   flags;            /* 保留，必须为 0 */
    uint32_t   reserved0;
    uint32_t   reserved1;
    uint64_t   epoch;            /* 必须等于头部的 epoch，否则本片镜像不可信 */
    uint8_t    bits[STFS_STORAGE_BITMAP_BITS_BYTES]; /* 位数据（低位在前） */
    uint32_t   crc32c;           /* 覆盖 [0, 560) */
    uint8_t    reserved_tail[460]; /* 补齐到 1024 B，必须为 0 */
} STFS_ALIGN8 stfs_storage_bitmap_shard_t;

/* ==========================================================================
 * 4. 几何与策略常量
 * ========================================================================== */

/** 默认簇大小（设计稿 §二.2：4 KB，可 16/64 KB）。 */
#define STFS_STORAGE_DEFAULT_CLUSTER_SIZE 4096u
#define STFS_STORAGE_MIN_CLUSTER_SIZE 4096u
#define STFS_STORAGE_MAX_CLUSTER_SIZE 65536u
/** 合法簇大小判定（v1 只允许三档）。
 * ★2026-12-16：**别名**到契约的 `STFS_CLUSTER_SIZE_VALID`（唯一实现点）。原先包 20 的
 *   `safepath.c`、包 40 的 `ledger.c`、D0 的 `d0_format_marker.c` 各写了一遍三档清单 ——
 *   这次一并收进来（同一个事实在自己家里写三遍最刺眼）。 */
#define STFS_STORAGE_CLUSTER_SIZE_VALID(cs) STFS_CLUSTER_SIZE_VALID(cs)

/** 几何最多由几段介质区间拼成（默认几何为 2 段：副总账前 / 副总账后）。 */
#define STFS_STORAGE_MAX_SEGMENTS 4u

/*
 * 紧急保留空间比例：5%，万分比整数（10-公共约定 §2：比例一律万分比，禁浮点）。
 * INV-8：**紧急保留空间不被常规写入占用**——检查必须在分配之前，
 * 不是写入失败之后再回滚（开发包 30 常见坑 4）。
 */
#define STFS_STORAGE_EMERGENCY_RESERVE_PERMYRIAD 500u
/** 万分比基数。 */
#define STFS_STORAGE_PERMYRIAD_BASE 10000u

/*
 * 默认几何的数据区起始：冻结布局的事件借用区 + 一个隔离带。
 * 该值等于 `stfs_disk_layout.h` 注释里的 secondary_min（67393），
 * 因此对任何满足 STFS_LAYOUT_MIN_PARTITION_SECTORS 的分区，
 * 默认数据区都不会与副总账区重叠。下面的静态断言把它钉在冻结常量上。
 */
#define STFS_STORAGE_DEFAULT_DATA_START_LBA 67393u

/** 默认几何中每段之间的隔离带扇区数（复用冻结布局的隔离带宽度）。 */
#define STFS_STORAGE_DEFAULT_META_GAP_SECTORS STFS_LAYOUT_SECONDARY_GAP_SECTORS

/**
 * 副总账区起始 LBA。
 *
 * **本宏只是别名，不是实现点**：规则的唯一实现在包 20 的 `stfs_disk_layout.h`
 * （`stfs_layout_secondary_ledger_lba()`，见 `10-公共约定` §14.4 / §14.5）。
 * 原先此处把同一个公式又写了一遍（注释自陈"与包 20 的实现规则一字不差"）——
 * 那正是 F 段要消除的**规则重复**：两侧漂移后消费者会读写到另一个扇区而全链路无一处报错。
 * 宏名保留，以免动 `storage.c` 的调用点。
 */
#define STFS_STORAGE_SECONDARY_LBA(total_sectors) \
    stfs_layout_secondary_ledger_lba((uint64_t)(total_sectors))

/** 覆盖 `total_sectors` 所需的分片数（向上取整）。 */
#define STFS_STORAGE_BITMAP_SHARD_COUNT(total_sectors) \
    ((uint32_t)(((total_sectors) + STFS_STORAGE_BITMAP_COVER_SECTORS - 1u) / \
                STFS_STORAGE_BITMAP_COVER_SECTORS))

/** 覆盖 `total_sectors` 所需的位置图区扇区数（头 + 分片）。 */
#define STFS_STORAGE_BITMAP_SECTORS_FOR(total_sectors) \
    (STFS_STORAGE_BITMAP_HEADER_SECTORS + \
     STFS_STORAGE_BITMAP_SHARD_COUNT(total_sectors) * STFS_STORAGE_BITMAP_SHARD_SECTORS)

/* ==========================================================================
 * 5. 盘面物理区域（zone）划分 —— **归属本包**（物理几何事实）
 *
 * 设计稿 §3.5 / §11.1（`新文件系统设计稿.txt:251-252` / `:443-445`）：
 *   「物理距离尽量远（**外圈/中圈/内圈**分布）」「恢复时**按物理区域分片扫描**」。
 * 这两句**没有指派实现者**；而包 50 的 `journal.h:685-686` 明写"本包**不发明第二份区域划分**"
 * ⇒ 区域表由调用方传入。**持有物理几何、簇 ↔ LBA 换算与设备自述权责的是本包**，
 * 故按 `COORDINATION.md` §5.9 判据 3「块做不了的活换块」，划分归本包
 * （包 30 现有的 `region_lba` / `region_sectors` 是**坏道位图区**的地址，**不是**盘面 zone）。
 *
 * 划分依据（**不许凭空定几区**）：
 *   1. **区数**由调用方给：`STFS_STORAGE_ZONE_DEFAULT_COUNT = 3` 对应设计稿的"外/中/内圈"
 *      三档；上限 `STFS_STORAGE_ZONE_MAX` 与包 50 的区域表容量同量级（消费方各自校验自己的上限）。
 *   2. **边界**由**几何**决定：数据区（= `stfs_st_geometry_t` 全部段的可寻址簇空间）按
 *      **簇数等分**，余数进前面的区；边界一律落在**簇边界**上。
 *   3. 区是**簇空间**里的连续区间 ⇒ **永远不含元数据区**：兼容区 / 主总账 / 引导表 /
 *      事件区 / 副总账 / 坏道位图区都**不在簇空间里**。多段几何下"一片跨段接缝"对应的是
 *      介质空洞（正是副总账所在区段），**不是**"把区域边界当成可写区域"。
 *      本包另有机器判据：任何几何段都必须**整段避开**冻结元数据区，否则拒绝划分。
 *
 * `start_cluster` / `clusters` 是簇空间的半开区间 `[start, start + clusters)`；
 * 需要 LBA 时一律经本包的簇 ↔ LBA 换算（第 15 节的 `stfs_st_cluster_lba`），
 * 别包**不得**自行换算。详见 `storage.h` §2 的 `stfs_st_zone_plan()`。
 * ========================================================================== */

/** 区数下限 / 上限（上限与包 50 的区域表容量同量级）。 */
#define STFS_STORAGE_ZONE_MIN_COUNT 1u
#define STFS_STORAGE_ZONE_MAX 8u
/** 设计稿的三档（外圈 / 中圈 / 内圈）。 */
#define STFS_STORAGE_ZONE_DEFAULT_COUNT 3u

/** 一个盘面物理区域（半开 `[start_cluster, start_cluster + clusters)`，簇空间）。 */
typedef struct stfs_st_zone {
    stfs_cluster_t start_cluster;
    uint32_t       clusters;
    uint32_t       reserved0;   /* v1 必须为 0 */
    uint32_t       reserved1;   /* v1 必须为 0 */
} STFS_ALIGN8 stfs_st_zone_t;

/* ---- 布局静态锁定 ---- */

STFS_STATIC_ASSERT(sizeof(stfs_storage_cluster_head_t) == STFS_STORAGE_CLUSTER_HEAD_BYTES,
                   "簇头部必须为 STFS_STORAGE_CLUSTER_HEAD_BYTES（8 字节）");
/* 字面量锁定：规范常量被改动时，这一条仍然要求头部的物理宽度是 8 字节
 * （否则"载荷 = 簇大小 − 头部"的载荷空间与 README §四 的表述会一起漂移）。 */
STFS_STATIC_ASSERT(sizeof(stfs_storage_cluster_head_t) == 8,
                   "簇头部物理宽度必须恰为 8 字节（载荷 = 簇大小 − 8）");
STFS_STATIC_ASSERT(offsetof(stfs_storage_cluster_head_t, flags) == 4,
                   "簇头部 flags 偏移必须为 4");
STFS_STATIC_ASSERT(sizeof(stfs_storage_bitmap_header_t) == 72,
                   "位图头部必须为 72 字节");
STFS_STATIC_ASSERT(sizeof(stfs_storage_bitmap_shard_t) == STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES,
                   "位图分片必须为 STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES（1024 字节）");
STFS_STATIC_ASSERT(offsetof(stfs_storage_bitmap_header_t, crc32c) == 68,
                   "位图头部 crc32c 偏移必须为 68（覆盖起点之前）");
STFS_STATIC_ASSERT(offsetof(stfs_storage_bitmap_shard_t, bits) == 48,
                   "位图分片 bits 偏移必须为 48");
STFS_STATIC_ASSERT(offsetof(stfs_storage_bitmap_shard_t, crc32c) == 560,
                   "位图分片 crc32c 偏移必须为 560（覆盖起点之前）");
STFS_STATIC_ASSERT(offsetof(stfs_storage_bitmap_shard_t, epoch) == 40,
                   "位图分片 epoch 偏移必须为 40");
STFS_STATIC_ASSERT(STFS_STORAGE_BITMAP_BITS_BYTES * 8u == STFS_STORAGE_BITMAP_COVER_SECTORS,
                   "每分片的位数必须恰好覆盖 COVER_SECTORS 个扇区");
STFS_STATIC_ASSERT(STFS_STORAGE_BITMAP_SHARD_SECTORS * STFS_ST_SECTOR_BYTES ==
                       STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES,
                   "分片记录大小必须等于其占用的扇区数");
STFS_STATIC_ASSERT(STFS_STORAGE_CLUSTER_HEAD_BYTES < STFS_STORAGE_MIN_CLUSTER_SIZE,
                   "簇头必须远小于簇大小");
STFS_STATIC_ASSERT(STFS_STORAGE_DEFAULT_DATA_START_LBA ==
                       STFS_LAYOUT_EVENT_BORROW_LBA + STFS_LAYOUT_EVENT_BORROW_SECTORS +
                           STFS_LAYOUT_SECONDARY_GAP_SECTORS,
                   "默认数据区起始必须紧跟冻结布局的紧急借用区 + 隔离带");
STFS_STATIC_ASSERT(STFS_STORAGE_DEFAULT_DATA_START_LBA < STFS_LAYOUT_MIN_PARTITION_SECTORS,
                   "默认数据区起始必须落在最小分区容量之内");
STFS_STATIC_ASSERT(sizeof(stfs_st_zone_t) == 24,
                   "盘面 zone 记录必须为 24 字节（B7：簇号 u64 + 簇数 + 两个保留字）");
STFS_STATIC_ASSERT(offsetof(stfs_st_zone_t, clusters) == 8,
                   "盘面 zone 的 clusters 偏移必须为 8（B7：簇号宽化到 8 字节之后）");
STFS_STATIC_ASSERT(STFS_STORAGE_ZONE_MIN_COUNT >= 1u && STFS_STORAGE_ZONE_MAX >= 3u,
                   "区数区间必须至少容得下设计稿的外/中/内三档");

#ifdef __cplusplus
}
#endif

#endif /* STFS_STORAGE_LAYOUT_H */
