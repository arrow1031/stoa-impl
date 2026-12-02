/*
 * file.c — 包 40（元数据引擎）· E2（§5.14）文件对象：open/close/read/write/truncate/seek/ioctl
 * ============================================================================
 * 骨架照抄目录层（`dir.c`）+ 审计 §5.13 配方；数据路径按**审计 §5.14 / §5.14.1 的定稿格式**：
 *
 *     [40 B 文件头][载荷内：16 B 块头 + 数据 …]              —— first_blk == 0（载荷内单块，无链）
 *     独立簇块：每簇 = [16 B 块头 + 数据 …]；**块头布局只有一种**：
 *        [used][flags][crc][reserved] —— **没有 next**；块序只由位置映射回答（P1）
 *     ★ 批 R1-v1退役：旧 v1 表示（`[next_blk][used][flags][reserved]` 的**内嵌链**）**已退役** ——
 *        `map_version == 0` 且 `first_blk != 0` 的旧字节按 **`CORRUPT`** 拒（单一格式：不认识即坏数据；
 *        **旧卷不再保证可读**）。
 *
 * 两种布局的**分界**是 §5.14.1 第 2 条给的载荷上限：数据 ≤ 1992 B（= 2048 − 40 − 16）
 * 放对象载荷内（`first_blk` 保留为 0，语义即"载荷内布局"）；超过上限 ⇒ 块链搬到独立簇、
 * `first_blk`/`block_count` 生效、属性 `alloc_bytes` 反映真实分配。**不发明第三种布局。**
 *
 * 零动态分配（INV-2）：小块头 / 512 B 搬运块留栈；段表、读游标和目录快照放在
 * 调用方 stage_memory 尾部的独立工作区。每个函数 LIFO 独占工作帧，嵌套收纳/撤出不覆盖父帧。
 * 包 30 字节范围 IO 逐块搬运；共享库不申请堆内存，不借用事务槽或 pack/object 镜像。
 */

#include "meta_internal.h"

/*
 * ★ 临时诊断（维护者 2026-11-13 批准；**默认关闭**）：把 `-6`（CORRUPT）钉到具体返回点。
 *
 * 用法：编 `stfs_use` 时加 `-DSTFS_META_TRACE_CORRUPT` ⇒ 每个 CORRUPT 返回点先在 stderr 打
 *   `[CORRUPT] file.c:<行号>`，然后**照常返回**（不改任何语义）。
 *
 * 为什么用宏包住 return：若写成 `trace(); return STFS_ERR_CORRUPT;`，在 `if (x) return ...;`
 *   这种**无花括号**分支里就变成两条语句 ⇒ return 变成**无条件**执行 ⇒ 语义被改。宏是**单语句**，安全。
 * 为什么默认关：40 在 freestanding（驱动 / T20）里编，**没有 stdio**；只有显式定义宏时才 include。
 */
#ifdef STFS_META_TRACE_CORRUPT
#include <stdio.h>
#define STFS_RET_CORRUPT()                                                     \
    do {                                                                       \
        (void)fprintf(stderr, "[CORRUPT] file.c:%d\n", __LINE__);              \
        return STFS_ERR_CORRUPT;                                               \
    } while (0)
#else
#define STFS_RET_CORRUPT() return STFS_ERR_CORRUPT
#endif

/*
 * ★ 覆盖面补丁（维护者 2026-11-13）：`STFS_RET_CORRUPT()` 只替换 `return STFS_ERR_CORRUPT;`，
 *   **漏掉两类形态**：三元式（`cond ? rc : STFS_ERR_CORRUPT`）与强转式（`return (int32_t)STFS_ERR_CORRUPT;`）。
 *   这两个宏补上那两类，**不改控制流**（三元仍是三元、return 仍是 return）。
 *   `STFS_CORRUPT_CODE()` 是可嵌入表达式的**逗号式**：先打 trace，再取 CORRUPT 的值。
 */
#ifdef STFS_META_TRACE_CORRUPT
#define STFS_TRACE_CORRUPT()                                                   \
    (void)fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__)
#define STFS_CORRUPT_CODE()                                                    \
    (fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__), STFS_ERR_CORRUPT)
#else
#define STFS_TRACE_CORRUPT() ((void)0)
#define STFS_CORRUPT_CODE() STFS_ERR_CORRUPT
#endif

/* ==========================================================================
 * 0. 盘上结构：小端 u32 读写与块链几何
 *
 * 为什么这些助手放在本文件而不是包外：它们**只解释** §5.14 的两个结构
 * （文件头 / 块头），属本包职责；对外保持 `stfs_meta_filehead_*` 两个面。
 * ========================================================================== */

static uint32_t file_rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void file_wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

/*
 * ★ B8（统一放宽）：**簇号是地址域 ⇒ u64**。文件头的 `first_blk` / `map_blk` 与位置映射记录里的
 *   段首 `first` 都用这一对助手逐字节读写（小端，与 `file_rd_u32`/`file_wr_u32` 同一风格）。
 *   计数域（`block_count` / 段长 `len` / 块内 `used`）**仍是 u32** —— 与库内一致口径相同：
 *   **地址 u64、计数 u32**（`stfs_meta_subject_chain_t` / `alloc_clusters` / `free_clusters` 同形）。
 *   注意这**不是**"两个版本"：宽度不由版本号表达，而由各结构自己的字段宽度表达（40/FREEZE.md §8）。
 */
static stfs_cluster_t file_rd_u64(const uint8_t *p)
{
    return (stfs_cluster_t)((uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
                            ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) |
                            ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) |
                            ((uint64_t)p[7] << 56));
}

static void file_wr_u64(uint8_t *p, stfs_cluster_t v)
{
    uint64_t x = (uint64_t)v;
    uint32_t i;

    for (i = 0u; i < 8u; i++) {
        p[i] = (uint8_t)((x >> (8u * i)) & 0xffu);
    }
}

/** 每块数据容量 = 该簇载荷 − 块头（§5.14 的 [块头][数据…] 逐字节推出来的唯一取值）。 */
static uint32_t file_block_cap(const stfs_meta_context_t *ctx)
{
    if (ctx->payload_bytes <= STFS_META_FILE_BLOCKHEAD_BYTES) {
        return 0u;
    }
    return ctx->payload_bytes - STFS_META_FILE_BLOCKHEAD_BYTES;
}

/*
 * ★ T12 / 批 R1-v1退役：**块头物理删除 `next`**（设计《批次任务书-R1块层位置映射》§2：
 *   块头 = `[used][flags][crc]` ⇒ 删除 `next_blk`；"下一块在哪"**只由位置映射回答** = P1）。
 *
 * **只有一种块头布局**：`[used][flags][crc][reserved]`（16 B）——载荷内单块（`first_blk == 0`）
 * 与独立簇块（`first_blk != 0`，块序由位置映射给出）**共用**它。
 * 旧 v1 布局（`[next_blk][used][flags][reserved]`，靠 `next` 串链）**已退役**：
 * `stfs_meta_filehead_validate()` 把"`map_version == 0` 且 `first_blk != 0`"的旧字节一律
 * 按 `CORRUPT` 拒掉（不按布局字段分叉）⇒ 本文件不再有任何"按 `next_blk` 走链"的读/写/校验路径，
 * `file_blockhead_put/get` 的 `layout` 分派只剩"载荷内单块"这一种历史写法（**无链**）。
 *   **几何不变**：块头仍是 16 B ⇒ `file_block_cap()` 与载荷上限一字不变 ✓。
 *
 * 为什么 `crc` 覆盖的是**本块头自己的字段**（`[used][flags][reserved]`，12 B）而不是块内数据：
 *   · **不重复**：包 30 的簇头 CRC32C 已经覆盖**整簇**（= 块头 + 数据）⇒ 这里再算一份数据 CRC 是
 *     重复的校验，且要校验它就必须把数据一起读进来 ⇒ 把"只读 16 B 块头"的路径放大成整块读；
 *   · **补上消失的那条判据**：旧 v1 块头的自洽靠 `next` 与链/块数交叉校验；现在没有 `next` ⇒ 那条
 *     校验不存在了 ⇒ 用块头**自校验 CRC32C** 顶上（判据只增不减 ✓；P2 自相似：每层都有校验）。
 *   残余字节 `reserved` 也必须在 CRC 覆盖内且必须为 0（否则等于给了"藏野数据"的缝）✓。
 */
#define FILE_BH_V1 0u
#define FILE_BH_V2 1u

/*
 * v2 块头字段偏移（`[used][flags][crc][reserved]`）。
 *
 * 为什么先落在本文件：`meta.h` 此刻由另一条流（分片主体表）共享 ⇒ 按"函数/结构级分工"先只动
 * 本文件；块头的**解释**本就在本文件（见文件头 §0 的说明：文件头/块头两个结构由本文件解释，
 * 对外只暴露 `stfs_meta_filehead_*`）。待共享窗口关闭后可纯搬家到 `meta.h` 的块头区（语义不变 ✓）。
 * 注意：**几何同宽**——v2 仍是 16 B ⇒ 偏移 0/4/8/12，`file_block_cap()` 不变 ✓。
 */
#define FILE_BH_V2_OFF_USED  0u
#define FILE_BH_V2_OFF_FLAGS 4u
#define FILE_BH_V2_OFF_CRC   8u
#define FILE_BH_V2_OFF_RSV   12u

/** v2 块头 CRC32C 的**唯一**计算处：`used`[0..3] + `flags`[4..7] + `reserved`[12..15]。 */
static uint32_t file_blockhead_v2_crc(uint32_t used, uint32_t flags)
{
    uint8_t buf[12];

    file_wr_u32(buf, used);
    file_wr_u32(buf + 4u, flags);
    file_wr_u32(buf + 8u, 0u);                 /* reserved 的规范值：0 */
    return stfs_sp_crc32c(buf, (size_t)sizeof(buf));
}

/* ==========================================================================
 * ★ B2（小文件合并）· pack 的**纯函数层**：几何折算 / 行编解码 / 成员定位
 *
 * 为什么先单独落这一层（本小步只做纯函数、**零盘上副作用**）：它是整批 B2 的**单一推导点**
 *   （已批准："单一推导点 `pack_member_locate`"）。写侧排槽、读侧步进、校验、空隙回收、工具侧
 *   都要问它"成员在第几簇第几字节" ⇒ 先把它做成"给一块缓冲就能算、能单测、能证伪"的面，
 *   再让盘上路径（对象创建/读写/回收）来调它。
 *   为什么放在 `file.c` 而不新增 `.c`：40 包的 `build.py` 用**显式源文件清单**（且 UEFI 侧同一清单）
 *   ⇒ 新增源文件要动构建脚本、把本步放大成"构建层改动"；纯函数放本文件符合既有分工
 *   （文件头/块头/位置映射的**解释**本就在本文件，见文件头 §0 与块头 v2 的说明）。
 *
 * **口径**：`40-元数据引擎/小文件合并-设计说明.md`；全部数字与推导：仓库根 `PROPOSAL-小文件合并-B2.md`
 *   （层级事实 §1、收益推导 §2、定稿 §12）。
 *
 * **为什么折算绝不能写成移位**：包 30 的簇头 8 B **不在**载荷空间内 ⇒ pack 载荷空间是
 *   `32 × payload_bytes`（4 KiB 簇 = 32 × 4088 = 130,816 B）的**首尾相接**，而 **4088 不是 2 的幂**
 *   ⇒ 载荷偏移 4088 的**同一字节**既在"第 0 簇第 4087 字节之后"，也是"第 1 簇第 0 字节"
 *   （`(4088 >> 12) == 0` 而正确答案是"跨 1 簇"）：任何 `>>` / `& (簇大小-1)` 的写法都**必错**。
 *   这正是本层第一条"有牙"的单测（见 `test/test_main.c` 的 `test_pack_geometry()`）。
 * ========================================================================== */

/** 行 CRC 覆盖字节数 = 行宽 − crc 槽（= 44；与元数据对象头、块头 v2 同一纪律）。 */
#define FILE_PACK_ROW_CRC_BYTES 44u

uint32_t stfs_meta_pack_row_crc(const stfs_meta_pack_row_t *row)
{
    uint8_t buf[FILE_PACK_ROW_CRC_BYTES];

    if (row == NULL) {
        return 0u;
    }
    /* ★ 序列化顺序**必须**与 `stfs_meta_pack_row_t` 的逐字节布局逐字对应（静态断言在 meta.h 把住）。 */
    file_wr_u64(buf + 0u, (stfs_cluster_t)row->file_id);
    file_wr_u32(buf + 8u, row->slot_off);
    file_wr_u32(buf + 12u, row->slot_bytes);
    file_wr_u32(buf + 16u, row->data_len);
    file_wr_u32(buf + 20u, row->blocks);
    file_wr_u32(buf + 24u, row->gap_bytes);
    file_wr_u32(buf + 28u, row->gen);
    file_wr_u32(buf + 32u, row->flags);
    file_wr_u32(buf + 36u, row->reserved0);
    file_wr_u32(buf + 40u, row->reserved1);
    return stfs_sp_crc32c(buf, (size_t)FILE_PACK_ROW_CRC_BYTES);
}

/** 在用行的**结构自洽**（不含 CRC）：0 = 自洽，非 0 = 必须红。 */
static int file_pack_row_inconsistent(const stfs_meta_pack_row_t *row)
{
    uint64_t sum;

    if (row->flags != (uint32_t)STFS_META_PACK_ROW_FLAG_USED) {
        return 1;                              /* 在用行**只能**是这一个 flags 取值 */
    }
    if (row->reserved0 != 0u || row->reserved1 != 0u) {
        return 1;                              /* 残余必须为 0（且**在 CRC 覆盖内** ⇒ 藏不住野数据） */
    }
    if (row->data_len == 0u) {
        return 1;                              /* 0 字节成员不存在（空文件的规范形是内联档） */
    }
    sum = (uint64_t)STFS_META_FILE_BLOCKHEAD_BYTES + (uint64_t)row->data_len +
          (uint64_t)row->gap_bytes;
    if (sum != (uint64_t)row->slot_bytes) {
        return 1;                              /* 槽长算式不符（u64 算 ⇒ 无溢出陷阱） */
    }
    return 0;
}

/** 48 B 是否**全 0**（空闲行的规范形；唯一）。 */
static int file_pack_row_all_zero(const uint8_t *buf)
{
    uint32_t i;

    for (i = 0u; i < STFS_META_PACK_ROW_BYTES; i++) {
        if (buf[i] != 0u) {
            return 0;
        }
    }
    return 1;
}

uint32_t stfs_meta_pack_row_encode(uint8_t *buf, uint32_t cap, const stfs_meta_pack_row_t *row)
{
    if (buf == NULL || row == NULL || cap < STFS_META_PACK_ROW_BYTES) {
        return 0u;
    }
    if (file_pack_row_inconsistent(row) != 0) {
        return 0u;                             /* 编不出"半合法"的行 ⇒ 写侧无法把坏行落盘 */
    }
    file_wr_u64(buf + 0u, (stfs_cluster_t)row->file_id);
    file_wr_u32(buf + 8u, row->slot_off);
    file_wr_u32(buf + 12u, row->slot_bytes);
    file_wr_u32(buf + 16u, row->data_len);
    file_wr_u32(buf + 20u, row->blocks);
    file_wr_u32(buf + 24u, row->gap_bytes);
    file_wr_u32(buf + 28u, row->gen);
    file_wr_u32(buf + 32u, row->flags);
    file_wr_u32(buf + 36u, row->reserved0);
    file_wr_u32(buf + 40u, row->reserved1);
    file_wr_u32(buf + 44u, stfs_meta_pack_row_crc(row));   /* CRC 的**唯一**计算处 */
    return STFS_META_PACK_ROW_BYTES;
}

stfs_status_t stfs_meta_pack_row_decode(const uint8_t *buf, uint32_t len,
                                        stfs_meta_pack_row_t *out)
{
    stfs_meta_pack_row_t row;
    uint32_t stored;

    if (buf == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (len < STFS_META_PACK_ROW_BYTES) {
        return STFS_ERR_INVALID_ARG;           /* 缓冲区不够**一行** ⇒ 参数错，不是数据坏 */
    }
    if (file_pack_row_all_zero(buf) != 0) {
        /* 空闲行：**整行全 0**是唯一规范形 ⇒ 出参填 0（`flags` 无 USED 位）。 */
        (void)memset(&row, 0, sizeof(row));
        *out = row;
        return STFS_OK;
    }
    row.file_id = (uint64_t)file_rd_u64(buf + 0u);
    row.slot_off = file_rd_u32(buf + 8u);
    row.slot_bytes = file_rd_u32(buf + 12u);
    row.data_len = file_rd_u32(buf + 16u);
    row.blocks = file_rd_u32(buf + 20u);
    row.gap_bytes = file_rd_u32(buf + 24u);
    row.gen = file_rd_u32(buf + 28u);
    row.flags = file_rd_u32(buf + 32u);
    row.reserved0 = file_rd_u32(buf + 36u);
    row.reserved1 = file_rd_u32(buf + 40u);
    stored = file_rd_u32(buf + 44u);
    /*
     * 校验顺序：**先自洽、后 CRC**。为什么这个顺序：自洽是"这一行**是否有资格**受 CRC 保护"的前提
     *   —— 若 `flags` 没有 USED 位却又不是全 0，那它既不是空闲行也不是合法在用行，此时拿 CRC 去
     *   保护一个**定义不明**的结构是本末倒置；两处都红 ⇒ 结果同为 `CORRUPT`（判据只增不减 ✓）。
     */
    if (file_pack_row_inconsistent(&row) != 0) {
        STFS_RET_CORRUPT();
    }
    if (stored != stfs_meta_pack_row_crc(&row)) {
        STFS_RET_CORRUPT();               /* 自校验不成立 ⇒ fail-closed */
    }
    /*
     * 出参带上**规范 CRC**（= 刚校验通过的那个值）：这样"解码→再编码"逐字节回到原字节
     * （往返恒等），且出参里**没有未初始化字段**（留脏值 = 给调用方一条看不见的野数据缝）。
     */
    row.crc32c = stored;
    *out = row;
    return STFS_OK;
}

stfs_status_t stfs_meta_pack_off_to_pos(uint32_t payload_bytes, uint64_t off,
                                        uint64_t *out_cluster_delta, uint32_t *out_in_cluster)
{
    uint64_t cluster_delta;
    uint32_t in_cluster;

    if (out_cluster_delta == NULL || out_in_cluster == NULL || payload_bytes == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (off >= STFS_META_PACK_SPACE_BYTES(payload_bytes)) {
        return STFS_ERR_INVALID_ARG;           /* 越出载荷空间 ⇒ 如实失败（不截断、不取模） */
    }
    /*
     * ★ **这里是"4088 不是 2 的幂"的唯一体现**：除以 `payload_bytes` 再取余（编译器的除法/取余
     *   会按常量或运行时常量正确实现），**绝不允许**改写成 `off >> 12` / `off & 0xfff`。
     *   出参语义：`cluster_delta` = 跨了几簇（0 基），`in_cluster` = 该簇载荷内的字节偏移。
     */
    cluster_delta = off / (uint64_t)payload_bytes;
    in_cluster = (uint32_t)(off % (uint64_t)payload_bytes);
    *out_cluster_delta = cluster_delta;
    *out_in_cluster = in_cluster;
    return STFS_OK;
}

stfs_status_t stfs_meta_pack_pos_to_off(uint32_t payload_bytes, uint64_t cluster_delta,
                                        uint32_t in_cluster, uint64_t *out_off)
{
    uint64_t off;

    if (out_off == NULL || payload_bytes == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (cluster_delta >= (uint64_t)STFS_META_PACK_CLUSTERS || in_cluster >= payload_bytes) {
        return STFS_ERR_INVALID_ARG;           /* 位置必须落在 pack 的几何内（越界 ⇒ 参数错） */
    }
    off = cluster_delta * (uint64_t)payload_bytes + (uint64_t)in_cluster;
    if (off >= STFS_META_PACK_SPACE_BYTES(payload_bytes)) {
        return STFS_ERR_INVALID_ARG;           /* 双保险：逆式的结果必须自洽落在空间内 */
    }
    *out_off = off;
    return STFS_OK;
}

stfs_status_t stfs_meta_pack_locate_in_rows(const uint8_t *table, uint32_t rows,
                                            uint32_t payload_bytes, uint64_t file_id,
                                            stfs_meta_pack_row_t *out)
{
    uint64_t space;
    uint32_t i;
    int found = 0;
    stfs_meta_pack_row_t hit;
    stfs_meta_pack_row_t row;

    if (table == NULL || out == NULL || payload_bytes == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    space = STFS_META_PACK_SPACE_BYTES(payload_bytes);
    (void)memset(&hit, 0, sizeof(hit));
    for (i = 0u; i < rows; i++) {
        stfs_status_t st = stfs_meta_pack_row_decode(table + (size_t)i * STFS_META_PACK_ROW_BYTES,
                                                     STFS_META_PACK_ROW_BYTES, &row);
        if (st != STFS_OK) {
            return st;                         /* ★ 任何一行坏 ⇒ 立刻 CORRUPT：**绝不跳过坏行** */
        }
        if ((row.flags & (uint32_t)STFS_META_PACK_ROW_FLAG_USED) == 0u) {
            continue;                          /* 空闲行 */
        }
        /* 槽必须整段落在载荷空间内（越界 ⇒ CORRUPT：坏数据，不是查无此人）。 */
        if ((uint64_t)row.slot_off + (uint64_t)row.slot_bytes > space) {
            STFS_RET_CORRUPT();
        }
        if (row.file_id == file_id) {
            if (found != 0) {
                STFS_RET_CORRUPT();       /* ★ 身份唯一性：同表内同一 file_id 两次 ⇒ 红 */
            }
            hit = row;
            found = 1;                         /* **不停**：扫完再定论（重复才算数） */
        }
    }
    if (found == 0) {
        return STFS_ERR_NOT_FOUND;             /* 查无此人 ≠ 结构坏了 */
    }
    *out = hit;
    return STFS_OK;
}

/* ==========================================================================
 * ★ B2 步骤 3a：**收纳判据与槽排布**（纯函数；零盘上副作用）
 *
 * 为什么先落这一层：写侧"成员入包"（§10 步骤 3）要问三个问题，且三问都只依赖入参
 *   （不读盘、不开事务）⇒ 先把它们做成纯函数，写侧与单测**共用同一个判据**，
 *   杜绝"写侧算一遍、校验侧另算一遍"的旁路（§3「单一推导点」的同一纪律）。
 * ========================================================================== */

/**
 * 打包资格（§4 已裁）：成员数据长度是否够格被收纳进 pack。
 *
 * 判据两条，**同时**成立才算合格：
 *   · ① **非内联档**：`data_len > STFS_META_FILE_PAYLOAD_DATA_BYTES`（1992）。
 *     内联档（≤ 1992）本来 0 个数据簇，打包只会变差 ⇒ 维护者已裁「不打包、保持内联」（§8-Q1，冻结）。
 *   · ② **槽 ≤ 半包**：`16 + data_len + G ≤ 半包`，`G = 0` 时化为 `data_len ≤ 65,392`（4 KiB 簇）。
 *     ⇒ 「2 × 半包 = 载荷空间」**不等于**「两个满成员都装得下」：槽区只有
 *     `130,816 − 4,088 = 126,728`（第 0 簇被成员表占用）；两个满半包成员
 *     （2 × 65,408）**放不进去**。但最坏情形（一个满半包成员）仍余
 *     `126,728 − 65,408 = 61,320 ≥ 16 + 1,993` ⇒ **「槽 ≤ 半包」恰好保证
 *     还有第二个成员的位置**（M ≥ 2 因此可证，不是口号），
 *     且单个成员**不能**独占整包（§4「槽 ≤ 半包 且 M ≥ 2」）。
 *
 * 返回 1 = 合格；0 = 不合格（含 `payload_bytes == 0` 的退化入参 —— 不猜几何）。
 * **不**在此处判 `M ≥ 2`：那是"收纳器一次至少收两个成员"的**过程**判据（§15.3 路线乙），
 *   不是单成员属性，故留给收纳器承担。
 */
uint32_t stfs_meta_pack_eligible(uint32_t payload_bytes, uint32_t data_len)
{
    uint64_t slot;

    if (payload_bytes == 0u) {
        return 0u;
    }
    if ((uint64_t)data_len <= (uint64_t)STFS_META_FILE_PAYLOAD_DATA_BYTES) {
        return 0u;                                  /* 内联档不打包（已冻结的裁定） */
    }
    slot = (uint64_t)STFS_META_FILE_BLOCKHEAD_BYTES + (uint64_t)data_len;  /* G = 0 的最小槽 */
    if (slot > STFS_META_PACK_HALF_SPACE_BYTES(payload_bytes)) {
        return 0u;                                  /* 超半包 ⇒ 会让单成员独占整包 */
    }
    return 1u;
}

/**
 * 成员块数 = `ceil(data_len / (payload_bytes − 16))`（**唯一**算法；写侧回填 `blocks`、
 * 校验侧比对 `Σused` 都调它，不许各自 ceil 一遍）。
 *
 * `payload_bytes <= 16`（块容量为 0）或 `data_len == 0` 或空指针 ⇒ `INVALID_ARG`（如实失败）。
 * 4 KiB 簇：块容量 4072 ⇒ `1993 ⇒ 1`、`4072 ⇒ 1`、`4073 ⇒ 2`、`65,392 ⇒ 17`。
 */
stfs_status_t stfs_meta_pack_blocks_for(uint32_t payload_bytes, uint32_t data_len,
                                        uint32_t *out_blocks)
{
    uint32_t cap;

    if (out_blocks == NULL || data_len == 0u ||
        payload_bytes <= STFS_META_FILE_BLOCKHEAD_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    cap = payload_bytes - STFS_META_FILE_BLOCKHEAD_BYTES;
    *out_blocks = (data_len + cap - 1u) / cap;
    return STFS_OK;
}

/**
 * **尾簇打包**的位置算：从 `next_off`（槽区字节游标）起紧排一个成员槽
 * `[块头 16 B][数据 data_len B][增长空隙 gap_bytes B]`。
 *
 * 为什么游标是**字节**（不是簇）：§2 收益来源第 1 条要求"末块只占实际字节" ⇒ 成员之间
 * **不留整簇**（§3 盘上模型）。`next_off` 由收纳器在**内存**里推进（§15.3：零持久游标）。
 *
 * 判据（全部如实返回，不夹带猜测）：
 *   · `payload_bytes == 0` / 空指针 / `data_len == 0` ⇒ `INVALID_ARG`；
 *   · `next_off` 必须落在**槽区**（`>= payload_bytes`，即第 1 簇起；第 0 簇被成员表占用）⇒ 否则 `INVALID_ARG`；
 *   · `next_off + 16 + data_len + gap_bytes > 载荷空间` ⇒ `NO_SPACE`（**空间不够 ≠ 参数错**）；
 *   · `gap_bytes` 无上界（由调用方给策略），但槽长算式用 u64 算，**不溢出**。
 *
 * 出参：`out_row` 的**几何字段**（`slot_off/slot_bytes/data_len/blocks/gap_bytes/flags`）已填，
 *   `file_id/gen/crc32c` **留 0** —— 它们属"身份"不属"几何"，由收纳器补（补完再
 *   `stfs_meta_pack_row_encode()` 落盘，**CRC 仍在唯一处算**）。`out_row` 先整体清 0
 *   ⇒ 不存在未初始化字段（行解码侧的同一条教训）。
 * 返回 `STFS_OK` 时 `*out_new_next = next_off + slot_bytes`（下一个成员的起始游标）。
 */
stfs_status_t stfs_meta_pack_slot_place(uint32_t payload_bytes, uint64_t next_off,
                                        uint32_t data_len, uint32_t gap_bytes,
                                        stfs_meta_pack_row_t *out_row,
                                        uint64_t *out_new_next)
{
    uint64_t space;
    uint64_t slot;
    uint32_t blocks = 0u;
    stfs_status_t rc;
    stfs_meta_pack_row_t row;

    if (payload_bytes == 0u || out_row == NULL || out_new_next == NULL || data_len == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (next_off < (uint64_t)payload_bytes) {
        return STFS_ERR_INVALID_ARG;                /* 槽区自第 1 簇起（第 0 簇 = 成员表） */
    }
    rc = stfs_meta_pack_blocks_for(payload_bytes, data_len, &blocks);
    if (rc != STFS_OK) {
        return rc;
    }
    space = STFS_META_PACK_SPACE_BYTES(payload_bytes);
    slot = (uint64_t)STFS_META_FILE_BLOCKHEAD_BYTES + (uint64_t)data_len + (uint64_t)gap_bytes;
    if (next_off > space || slot > space - next_off) {
        return STFS_ERR_NO_SPACE;                   /* 放不下 ⇒ 如实失败（绝不截断/搬家） */
    }
    (void)memset(&row, 0, sizeof(row));
    row.slot_off = (uint32_t)next_off;              /* 槽区起点 ≤ 130,816 < 2^32 ⇒ 不裁位 */
    row.slot_bytes = (uint32_t)slot;
    row.data_len = data_len;
    row.blocks = blocks;
    row.gap_bytes = gap_bytes;
    row.flags = (uint32_t)STFS_META_PACK_ROW_FLAG_USED;
    *out_row = row;
    *out_new_next = next_off + slot;
    return STFS_OK;
}

/* ==========================================================================
 * ★ B2（小文件合并）· 步骤 2 小步 ②：pack 对象的**容器头 put/get** 与建 / 读 / 回收
 *
 * 盘上分区（**obj_scratch 坐标**，见 `meta.h` 的 pack 小节与提案 §14.1 的坐标统一）：
 *   `[0,72)` 对象头 · `[72,120)` 容器头（48 B，形制 = `stfs_meta_table_head_t`）·
 *   `[120, 4056)` 行数组（82 × 48）· `[4056,4088)` 残余**恒 0** · `[4088, 130816)` 槽区。
 *
 * 为什么容器头**逐字段显式序列化**而不直接把结构体写下去：容器头是**盘上格式**，
 *   它的落法必须与"结构体在宿主上的布局/对齐/端序"解耦（本仓纪律：单一格式、逐字段小端）；
 *   结构体只作**内存视图**，字段偏移由 `meta.h` 的 `offsetof` 静态断言钉死。
 * 为什么校验**不复制**：容器头与元数据表容器头同形制，判据只有一条 ——
 *   走小步 ① 抽出的 `stfs_meta_table_head_check_magic()`（魔数参数化），本层只提供"参数该取什么"。
 * ========================================================================== */

/** pack 容器头落盘（对象内容 `[72,120)`，48 B 逐字段小端；**唯一**写入处）。 */
static void file_pack_head_put(uint8_t *content, const stfs_meta_table_head_t *head)
{
    uint8_t *p = content + STFS_META_OBJECT_HEAD_BYTES;

    file_wr_u64(p + 0u, (stfs_cluster_t)head->magic);
    file_wr_u32(p + 8u, head->struct_size);
    file_wr_u32(p + 12u, head->version);
    file_wr_u32(p + 16u, head->kind);
    file_wr_u32(p + 20u, head->count);
    file_wr_u32(p + 24u, head->capacity);
    file_wr_u32(p + 28u, head->reserved0);
    file_wr_u64(p + 32u, (stfs_cluster_t)head->epoch);
    file_wr_u64(p + 40u, (stfs_cluster_t)head->next_id);
}

/** 从对象内容解出容器头（**不含任何判据**；判据全在 `stfs_meta_pack_object_check()`）。 */
static void file_pack_head_get(const uint8_t *content, stfs_meta_table_head_t *out)
{
    const uint8_t *p = content + STFS_META_OBJECT_HEAD_BYTES;

    out->magic = (uint64_t)file_rd_u64(p + 0u);
    out->struct_size = file_rd_u32(p + 8u);
    out->version = file_rd_u32(p + 12u);
    out->kind = file_rd_u32(p + 16u);
    out->count = file_rd_u32(p + 20u);
    out->capacity = file_rd_u32(p + 24u);
    out->reserved0 = file_rd_u32(p + 28u);
    out->epoch = (uint64_t)file_rd_u64(p + 32u);
    out->next_id = (uint64_t)file_rd_u64(p + 40u);
}

stfs_status_t stfs_meta_pack_object_check(const stfs_meta_object_head_t *obj_head,
                                          const uint8_t *content, uint32_t content_bytes,
                                          uint32_t payload_bytes,
                                          stfs_meta_table_head_t *out_table)
{
    stfs_meta_table_head_t th;
    uint32_t cap, i;
    uint64_t total, space, row_off, res_from;
    stfs_status_t rc;

    if (obj_head == NULL || content == NULL || payload_bytes <= STFS_META_PACK_ROW0_OFF) {
        return STFS_ERR_INVALID_ARG;   /* 几何不成立（簇太小装不下对象头 + 容器头） */
    }
    total = (uint64_t)STFS_META_PACK_CLUSTERS * (uint64_t)payload_bytes;
    if ((uint64_t)content_bytes < total) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    /*
     * ① 对象头：pack 是**定长单位** ⇒ 三项几何必须逐字相符。
     *   `kind` 在这里**再查一遍**（`object_load` 已按期望类型查过）不是重复：
     *   本函数是**可独立单测**的校验面，不该把"谁能通过"寄托在调用方的参数上。
     */
    if (obj_head->kind != (uint32_t)STFS_META_OBJ_PACK ||
        obj_head->cluster_count != (uint32_t)STFS_META_PACK_CLUSTERS ||
        obj_head->payload_len != STFS_META_PACK_PAYLOAD_LEN(payload_bytes)) {
        STFS_RET_CORRUPT();
    }
    /* ② 容器头：走小步 ① 的**同一条**判据核（魔数参数化）——本层不复制校验。 */
    file_pack_head_get(content, &th);
    cap = STFS_META_PACK_ROW_CAP(payload_bytes);
    rc = stfs_meta_table_head_check_magic(&th, STFS_META_PACK_MAGIC,
                                          (uint32_t)STFS_META_OBJ_PACK,
                                          STFS_META_PACK_ROW_BYTES, cap,
                                          STFS_META_PACK_TABLE_BYTES(payload_bytes));
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * ③ 行区自洽（`count` 与行区**互相**为证）：
     *   · `[0, count)` 必须**都是在用行**（中间夹一个空闲行 ⇒ 那是错位/静默缝 ⇒ 红）；
     *   · `[count, cap)` 必须**整行全 0** —— ★ 这就是"空闲行 = 48 B 全 0"这条判据的落点：
     *     空闲行**只此一种规范形**（不是"没置 USED 位"就算空闲）。它的**有牙**之处在于
     *     `stfs_meta_pack_row_decode()`：**全 0** 才回一个 `flags == 0` 的行；只要那 48 B 里有
     *     **任何一个非 0 字节**，解出来的行就一定过不了"结构自洽 + CRC"⇒ 当场 `CORRUPT`
     *     （于是 `[count, cap)` 里藏着的任何"半行/野字节"都无处可藏）；
     *   · 在用行的槽必须整段落在**槽区**（≥ 第 1 簇起点、≤ 载荷空间末端）——
     *     残余区恒 0 ⇒ 槽区自第 1 簇起，这一条与 ④ 是同一几何的两面。
     *   `stfs_meta_pack_row_decode()` 已逐行做 CRC 与结构自洽 ⇒ 坏行**立刻**红、不被跳过。
     */
    space = STFS_META_PACK_SPACE_BYTES(payload_bytes);
    row_off = (uint64_t)STFS_META_PACK_ROW0_OFF;
    for (i = 0u; i < cap; i++) {
        stfs_meta_pack_row_t row;

        rc = stfs_meta_pack_row_decode(content + row_off + (size_t)i * STFS_META_PACK_ROW_BYTES,
                                       STFS_META_PACK_ROW_BYTES, &row);
        if (rc != STFS_OK) {
            return rc;
        }
        if ((row.flags & (uint32_t)STFS_META_PACK_ROW_FLAG_USED) == 0u) {
            if (i < th.count) {
                STFS_RET_CORRUPT();   /* count 之内出现空闲行 ⇒ 表不是"紧密前段" */
            }
            continue;
        }
        if (i >= th.count) {
            STFS_RET_CORRUPT();       /* count 之外还有在用行 ⇒ count 在撒谎 */
        }
        if (row.slot_off < payload_bytes ||
            (uint64_t)row.slot_off + (uint64_t)row.slot_bytes > space) {
            STFS_RET_CORRUPT();
        }
    }
    /*
     * ⑤ ★ 步骤 5-β：槽区**互不重叠**（同一个 pack 内两个在用行的
     *   `[slot_off, slot_off + slot_bytes)` 两两不得交叠）。
     *   为什么这条必须有牙：行表是"谁的数据住在哪"的**唯一**权威 —— 两行交叠 ⇒ 同一段字节
     *   同时是两个人的数据 ⇒ 读出来的是**静默**的错内容（没有任何 CRC 会红：两份字节各自
     *   合法，冲突只在**区间**上）⇒ 正是"最难发现、最该拦住"的一类坏。
     *   为什么 O(n²) 且**只直接读两个 u32 字段**（不再走 stfs_meta_pack_row_decode）：
     *   `[0, count)` 的每一行在上面 ③ 里已经逐行完整核过（结构自洽 + CRC）⇒ 这里只需要
     *   `slot_off`(第 8 字节) 与 `slot_bytes`(第 12 字节)；再算一遍 CRC 是白费。
     *   规模有界：`count ≤ cap`（容器判据把住），4 KiB 簇 ⇒ cap = 82 ⇒ 最多 3,321 对比较。
     *   为什么**不**顺手要求"按 slot_off 递增"：格式要求的是**不重叠**；把"有序"也立成判据，
     *   会挡住将来正当的**压实**实现（那是实现纪律，不是格式判据）。判据只增不减 —— 这里
     *   只加"不重叠"这一条，且它比"有序"更贴格式定义。
     *   区间用 u64 求和（`slot_off`/`slot_bytes` 都是 u32 ⇒ 和不会回绕）。
     */
    for (i = 0u; i < th.count; i++) {
        const uint8_t *pa = content + row_off + (size_t)i * STFS_META_PACK_ROW_BYTES;
        uint64_t       a_beg = (uint64_t)file_rd_u32(pa + 8u);
        uint64_t       a_end = a_beg + (uint64_t)file_rd_u32(pa + 12u);
        uint32_t       j;

        for (j = i + 1u; j < th.count; j++) {
            const uint8_t *pb = content + row_off + (size_t)j * STFS_META_PACK_ROW_BYTES;
            uint64_t       b_beg = (uint64_t)file_rd_u32(pb + 8u);
            uint64_t       b_end = b_beg + (uint64_t)file_rd_u32(pb + 12u);

            if (a_beg < b_end && b_beg < a_end) {
                STFS_RET_CORRUPT();   /* 两行交叠 ⇒ 数据会被互相压掉，绝不认 */
            }
        }
    }
    /* ④ 第 0 簇的行区残余（`ROW0_OFF + cap × 48` 到本簇载荷末端）**恒 0**。 */
    res_from = row_off + (uint64_t)cap * STFS_META_PACK_ROW_BYTES;
    for (i = (uint32_t)res_from; i < payload_bytes; i++) {
        if (content[i] != 0u) {
            STFS_RET_CORRUPT();
        }
    }
    if (out_table != NULL) {
        *out_table = th;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_pack_create(stfs_meta_context_t *ctx, stfs_cluster_t *out_cluster)
{
    stfs_meta_object_desc_t desc;
    stfs_meta_table_head_t th;
    stfs_cluster_t first = 0u;
    uint8_t *content;
    uint32_t payload_len, clusters = 0u;
    uint64_t total;
    stfs_status_t rc;

    if (ctx == NULL || out_cluster == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->payload_bytes <= STFS_META_PACK_ROW0_OFF) {
        return STFS_ERR_INVALID_ARG;   /* 簇太小、几何不成立：如实拒，不将就 */
    }
    total = (uint64_t)STFS_META_PACK_CLUSTERS * (uint64_t)ctx->payload_bytes;
    if (ctx->obj_scratch == NULL || (uint64_t)ctx->obj_scratch_bytes < total) {
        /* **先判缓冲再申请簇**：否则会出现"簇已申请、内容却没地方组"的失败回收窗口。 */
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    content = ctx->obj_scratch;
    payload_len = STFS_META_PACK_PAYLOAD_LEN(ctx->payload_bytes);
    (void)memset(content, 0, (size_t)total);
    /*
     * 空容器的规范内容：整块 0 + 容器头 + 对象头（`object_build` 写）。
     *   · 行数组全 0 ⇒ 82 个空闲行 = 唯一规范形（不经编码函数，见小步 ③ 的口径）；
     *   · 残余 `[4056,4088)` 也已被上面这次 memset 清 0 ⇒ 满足本层 ④ 的判据。
     */
    (void)memset(&th, 0, sizeof(th));
    th.magic = STFS_META_PACK_MAGIC;
    th.struct_size = (uint32_t)sizeof(th);
    th.version = STFS_META_FORMAT_VERSION;
    th.kind = (uint32_t)STFS_META_OBJ_PACK;
    th.count = 0u;                              /* 一个成员都没有 */
    th.capacity = STFS_META_PACK_ROW_CAP(ctx->payload_bytes);
    th.epoch = 0u;
    th.next_id = 0u;
    file_pack_head_put(content, &th);

    rc = stfs_meta_alloc_clusters(ctx, (uint32_t)STFS_META_PACK_CLUSTERS,
                                 (uint32_t)STFS_ST_PURPOSE_NORMAL, &first);
    if (rc != STFS_OK) {
        return rc;                              /* 没拿到簇 ⇒ 一个字节都没写（无半成品） */
    }
    (void)memset(&desc, 0, sizeof(desc));
    desc.kind = (uint32_t)STFS_META_OBJ_PACK;
    desc.gen = 1u;                              /* 0 是非法世代号（0 = 尚未建立） */
    /*
     * **就地组装例外**（C-46 先例，`cow.c::stfs_meta_object_build` 的入参约定）：
     * 内容已在 `content + 72` 处备好 ⇒ 传"载荷指针 = content + 72" ⇒ 它只清对象头区、
     * **跳过拷贝与尾部补零**（尾部本来就已经是 0）。
     * 这样**对象头 CRC 仍只有一处实现**（`object_build`），本层不自己算对象头。
     */
    rc = stfs_meta_object_build(&desc, content + STFS_META_OBJECT_HEAD_BYTES, payload_len,
                                content, (uint32_t)total, ctx->payload_bytes, &clusters);
    if (rc != STFS_OK || clusters != (uint32_t)STFS_META_PACK_CLUSTERS) {
        /* 组装失败 / 推出别的簇数 ⇒ 立刻归还：此时首簇**尚无任何指针引用**。 */
        (void)stfs_meta_object_free(ctx, first, (uint32_t)STFS_META_PACK_CLUSTERS);
        return (rc != STFS_OK) ? rc : STFS_CORRUPT_CODE();
    }
    rc = stfs_meta_object_write_prepared(ctx, first, clusters, content);
    if (rc != STFS_OK) {
        /* 写失败 ⇒ 同样直释放（与 `file_chain_release_segs()` 对"已申请、尚无人引用"同一纪律）。 */
        (void)stfs_meta_object_free(ctx, first, (uint32_t)STFS_META_PACK_CLUSTERS);
        return rc;
    }
    *out_cluster = first;
    return STFS_OK;
}

stfs_status_t stfs_meta_pack_load(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                  stfs_meta_object_head_t *out_head,
                                  const uint8_t **out_content,
                                  stfs_meta_table_head_t *out_table)
{
    stfs_meta_object_head_t head;
    const uint8_t *payload = NULL;
    stfs_status_t rc;

    if (ctx == NULL || cluster == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 期望类型**写死** pack；簇数也写死 32（pack 是定长单位）⇒ 错对象/错簇数**立刻**红。 */
    rc = stfs_meta_object_load(ctx, cluster, (uint32_t)STFS_META_PACK_CLUSTERS,
                               (uint32_t)STFS_META_OBJ_PACK, &head, &payload);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_pack_object_check(&head, payload - STFS_META_OBJECT_HEAD_BYTES,
                                     ctx->obj_scratch_bytes, ctx->payload_bytes, out_table);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_head != NULL) {
        *out_head = head;
    }
    if (out_content != NULL) {
        *out_content = payload - STFS_META_OBJECT_HEAD_BYTES;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_pack_release(stfs_meta_context_t *ctx, stfs_cluster_t cluster)
{
    /*
     * **直释放**：无脚印、无冷却。这不是旁路 —— B10 的脚印 + 冷却针对的是**被引用过**的簇
     * （本批步骤 5），而 pack 在"创建成功但调用方尚未让成员引用它"的窗口里就是
     * "已申请、尚无人引用"（`file_chain_release_segs()` 的同一先例）。
     * 被引用之后的归还由 CoW / 回收路径决定，本函数不越界、不做回收判定。
     */
    return stfs_meta_object_free(ctx, cluster, (uint32_t)STFS_META_PACK_CLUSTERS);
}


/**
 * 成员数据在 pack **镜像**里的字节区间 —— **唯一坐标推导点**（写侧组装与读侧定位共用）。
 *
 * 坐标口径（提案 §14.1 已核实、与 §4 分区同一坐标）：`ctx->obj_scratch` 的 `[0,72)` 是对象头，
 *   但 pack 的「载荷空间」就是**整个对象镜像**（对象写路径按 `clusters × payload_bytes` 一整段写，
 *   见 `cow.c` 的 `stfs_meta_object_write_prepared`）⇒ **槽偏移 `slot_off` 直接是镜像下标**，
 *   成员数据首字节 = `slot_off + 16`（成员自己的 16 B 块头），**不必**再加减 72。
 *   （早前实现多加了 72：那会把每个成员的数据整体后移 72 字节 —— 越出自己声明的槽区，
 *     末成员还会越出镜像缓冲。本函数把这件事钉在**一处**，读写两侧不再各自加减。）
 *
 * 为什么经 `stfs_meta_pack_off_to_pos()` / `pos_to_off()` 而不是直接加：`4088` 不是 2 的幂
 *   ⇒「载荷偏移 ↔（簇下标, 簇内偏移）」的换算是**唯一折算点**（禁移位：`4088 >> 12 == 0`，
 *   而正确答案是「跨 1 簇、簇内 0」）。数据区间是否落在载荷空间内必须按这处坐标判，
 *   折出来的规范偏移（往返恒等）就是写侧要落的地址。
 *
 * 失败口径：起点越出载荷空间 / 逆式不自洽 / 区间越过末端 ⇒ `CORRUPT`（宁可红，绝不越界）。
 */
static stfs_status_t file_pack_member_span(uint32_t payload_bytes, uint32_t slot_off,
                                           uint32_t data_len, uint64_t *out_off)
{
    uint64_t space = STFS_META_PACK_SPACE_BYTES(payload_bytes);
    uint64_t off = (uint64_t)slot_off + (uint64_t)STFS_META_FILE_BLOCKHEAD_BYTES;
    uint64_t cluster_delta, canon;
    uint32_t in_cluster;

    if (out_off == NULL || data_len == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_meta_pack_off_to_pos(payload_bytes, off, &cluster_delta, &in_cluster) != STFS_OK) {
        STFS_RET_CORRUPT();
    }
    if (stfs_meta_pack_pos_to_off(payload_bytes, cluster_delta, in_cluster, &canon) != STFS_OK ||
        canon != off) {
        STFS_RET_CORRUPT();
    }
    if ((uint64_t)data_len > space - canon) {
        STFS_RET_CORRUPT();
    }
    *out_off = canon;
    return STFS_OK;
}

/* ==========================================================================
 * ★ B2（小文件合并）· 步骤 3b-i：pack **镜像组装器**（纯内存；零盘上副作用、零动态分配）
 *
 * 为什么单独成层：`stfs_meta_pack_create()` 建的是**空容器**（`count == 0`）；而"一个 pack 装 N 个
 *   成员"要求**行区 + 槽区在一次整对象写之前就已全部写好**（提案 §16.2 的裁定核心：多成员 pack 的
 *   可行性来自"所有行/数据先于任何引用写好"，不来自"一次事务切 N 个头"）。抽成纯函数换来三件事：
 *     ① 不经盘即可被 `stfs_meta_pack_object_check()` 逐条核（判据能被证明有牙，也能被证明不过度）；
 *     ② 收纳（相 A）与"成员变更重写整包"（步骤 5）共用**同一处**组装 ⇒ 不存在第二套排槽/编行实现；
 *     ③ INV-2：镜像缓冲由**调用方**提供 —— 40 层"任何一次再读对象都会冲掉 `obj_scratch`"（`file.c:4020`
 *        的实测教训）⇒ 镜像绝不能住在 `obj_scratch` 里。
 *
 * 三遍同一算法（判据先于字节、末游标自检）：第 ① 遍只算不写（容量 / 行数 / 资格 / 身份唯一 / 槽排布），
 *   任何一条不成立即刻返回、**一个字节都不写**；第 ② 遍落行与容器头；第 ③ 遍落成员数据。
 *   `stfs_meta_pack_slot_place()` 是纯函数 ⇒ 三遍结果必然同址，末游标不等即 `CORRUPT`
 *   （把"两遍漂移"变成**立刻可见**的红，而不是一颗安静的错位）。
 * ========================================================================== */
stfs_status_t stfs_meta_pack_image_build(uint32_t payload_bytes,
                                         const stfs_meta_pack_in_t *members, uint32_t n,
                                         stfs_meta_pack_fill_fn fill, void *user,
                                         uint8_t *image, uint32_t image_bytes,
                                         stfs_meta_pack_row_t *out_rows, uint32_t row_cap,
                                         uint32_t *out_rows_n)
{
    stfs_meta_table_head_t th;
    stfs_meta_object_desc_t desc;
    stfs_meta_pack_row_t row;
    uint64_t space, dry, dry_b, doff;
    uint32_t payload_len, clusters = 0u;
    uint32_t i, j;
    stfs_status_t rc;

    if (payload_bytes == 0u || members == NULL || fill == NULL || image == NULL ||
        out_rows_n == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (n < 2u) {
        return STFS_ERR_INVALID_ARG;   /* M >= 2：**每个 pack 的容量判据**（提案 §16.2），不是每事务成员数 */
    }
    if (out_rows != NULL && row_cap < n) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    space = STFS_META_PACK_SPACE_BYTES(payload_bytes);
    if (space > (uint64_t)0xFFFFFFFFu) {
        return STFS_ERR_INVALID_ARG;   /* 加性防溢出闸门（同 `object_write_prepared` 的口径） */
    }
    if ((uint64_t)image_bytes < space) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (n > STFS_META_PACK_ROW_CAP(payload_bytes)) {
        return STFS_ERR_NO_SPACE;      /* 行区先满（行是定宽 48 B，装不下就是装不下） */
    }

    /* ---- ① 只算不写 ---- */
    dry = (uint64_t)payload_bytes;     /* 槽区自第 1 簇起（第 0 簇 = 成员表） */
    for (i = 0u; i < n; i++) {
        if (members[i].subject.kind != (uint32_t)STFS_SUBJECT_FILE) {
            return STFS_ERR_INVALID_ARG;   /* 成员必须是**文件**主体（别的 kind 不进成员表） */
        }
        if (stfs_meta_pack_eligible(payload_bytes, members[i].data_len) == 0u) {
            return STFS_ERR_INVALID_ARG;   /* 内联档 / 超半包 ⇒ 资格不符（3a 的唯一判据） */
        }
        for (j = 0u; j < i; j++) {
            if (members[j].subject.a == members[i].subject.a) {
                return STFS_ERR_INVALID_ARG;   /* 同一文件出现两次 ⇒ 表里会有两行同身份 */
            }
        }
        rc = stfs_meta_pack_slot_place(payload_bytes, dry, members[i].data_len, 0u, &row, &dry);
        if (rc != STFS_OK) {
            return rc;                 /* NO_SPACE：如实拒（绝不裁成员、绝不截断、绝不搬家） */
        }
        rc = file_pack_member_span(payload_bytes, row.slot_off, members[i].data_len, &doff);
        if (rc != STFS_OK) {
            return rc;                 /* 排好的槽必须整段落在载荷空间内（越界 = 几何漂移 ⇒ 红） */
        }
    }

    /* ---- ② 落行与容器头 ---- */
    (void)memset(image, 0, (size_t)space);   /* 空闲行 / 残余 / 未用槽区的唯一规范形 = 全 0 */
    dry_b = (uint64_t)payload_bytes;
    for (i = 0u; i < n; i++) {
        rc = stfs_meta_pack_slot_place(payload_bytes, dry_b, members[i].data_len, 0u, &row, &dry_b);
        if (rc != STFS_OK) {
            STFS_RET_CORRUPT();   /* ① 已证可排 ⇒ 这里失败只能是两遍漂移（立刻红） */
        }
        row.file_id = members[i].subject.a;   /* 身份 = 文件对象头的 id（唯一来源：主体 a） */
        row.gen = members[i].gen;             /* 世代必须 == 成员文件对象头的 gen（跨校验） */
        if (stfs_meta_pack_row_encode(image + STFS_META_PACK_ROW0_OFF +
                                      (size_t)i * STFS_META_PACK_ROW_BYTES,
                                      STFS_META_PACK_ROW_BYTES, &row) !=
            STFS_META_PACK_ROW_BYTES) {
            STFS_RET_CORRUPT();
        }
        if (out_rows != NULL) {
            out_rows[i] = row;         /* 行结构（含 slot_off）交给调用方换头用 */
        }
    }
    if (dry_b != dry) {
        /* 两遍同址是纯函数的**可观测后果**：不等 ⇒ 组装算法已经不纯（立刻红，不放它过去）。 */
        STFS_RET_CORRUPT();
    }
    (void)memset(&th, 0, sizeof(th));
    th.magic = STFS_META_PACK_MAGIC;
    th.struct_size = (uint32_t)sizeof(th);
    th.version = STFS_META_FORMAT_VERSION;
    th.kind = (uint32_t)STFS_META_OBJ_PACK;
    th.count = n;
    th.capacity = STFS_META_PACK_ROW_CAP(payload_bytes);
    th.epoch = 0u;                     /* 容器是**几何**容器：epoch / next_id 无语义，恒 0 */
    th.next_id = 0u;
    file_pack_head_put(image, &th);

    /* ---- ③ 落成员数据（按已排好的槽紧填；跨簇由 40 层的簇内区间写负责，本层只管字节） ---- */
    dry_b = (uint64_t)payload_bytes;
    for (i = 0u; i < n; i++) {
        rc = stfs_meta_pack_slot_place(payload_bytes, dry_b, members[i].data_len, 0u, &row, &dry_b);
        if (rc != STFS_OK) {
            STFS_RET_CORRUPT();
        }
        rc = file_pack_member_span(payload_bytes, row.slot_off, members[i].data_len, &doff);
        if (rc != STFS_OK) {
            STFS_RET_CORRUPT();   /* ① 已证可排 ⇒ 这里失败只能是几何漂移（立刻红） */
        }
        rc = fill(user, &members[i].subject, members[i].data_len, image + doff);
        if (rc != STFS_OK) {
            return rc;   /* 镜像与出参可能只写了一半 ⇒ 调用方**必须整份丢弃**（不许落盘） */
        }
    }

    /* 对象头：**唯一**实现走 `stfs_meta_object_build()`（就地组装例外：载荷已在 [72,..) 备好） */
    payload_len = STFS_META_PACK_PAYLOAD_LEN(payload_bytes);
    (void)memset(&desc, 0, sizeof(desc));
    desc.kind = (uint32_t)STFS_META_OBJ_PACK;
    desc.gen = 1u;                     /* 0 是非法世代号（0 = 尚未建立） */
    rc = stfs_meta_object_build(&desc, image + STFS_META_OBJECT_HEAD_BYTES, payload_len,
                               image, (uint32_t)space, payload_bytes, &clusters);
    if (rc != STFS_OK || clusters != (uint32_t)STFS_META_PACK_CLUSTERS) {
        return (rc != STFS_OK) ? rc : STFS_CORRUPT_CODE();
    }
    *out_rows_n = n;
    return STFS_OK;
}

static void file_blockhead_put(uint8_t *b, uint32_t layout, uint32_t next_blk, uint32_t used,
                               uint32_t flags)
{
    if (layout == FILE_BH_V2) {
        file_wr_u32(b + FILE_BH_V2_OFF_USED, used);
        file_wr_u32(b + FILE_BH_V2_OFF_FLAGS, flags);
        file_wr_u32(b + FILE_BH_V2_OFF_CRC, file_blockhead_v2_crc(used, flags));
        file_wr_u32(b + FILE_BH_V2_OFF_RSV, 0u);
        (void)next_blk;                        /* ★ v2 **没有** next 字段可写 ✓ */
        return;
    }
    file_wr_u32(b + STFS_META_FILE_BLOCK_OFF_NEXT, next_blk);
    file_wr_u32(b + STFS_META_FILE_BLOCK_OFF_USED, used);
    file_wr_u32(b + STFS_META_FILE_BLOCK_OFF_FLAGS, flags);
    file_wr_u32(b + STFS_META_FILE_BLOCK_OFF_FLAGS + 4u, 0u);
}

/**
 * 解出块头字段。**调用方必须按文件头的 `map_version` 传对布局**（传错 ⇒ v2 上会把 `used` 当
 * 簇号解释 —— 那正是"按链解释映射卷"的读错内容，所以本函数不做自动嗅探：**不猜** ✓）。
 *
 * v2 分支顺带做块头自校验（CRC + `reserved == 0`）：任何不符 ⇒ `CORRUPT`（fail-closed ✓）。
 * v2 的 `next_blk` 出参恒为 0 —— 不是为了"兼容"，而是让"忘了分派"的调用方**立刻就错**（0 是
 * "无下一块"哨兵 ⇒ 走链的代码会立刻停在第一块，而不是走到一个假簇上去）。
 */
static stfs_status_t file_blockhead_get(const uint8_t *b, uint32_t layout, uint32_t *next_blk,
                                        uint32_t *used, uint32_t *flags)
{
    if (layout == FILE_BH_V2) {
        uint32_t u = file_rd_u32(b + FILE_BH_V2_OFF_USED);
        uint32_t f = file_rd_u32(b + FILE_BH_V2_OFF_FLAGS);
        uint32_t c = file_rd_u32(b + FILE_BH_V2_OFF_CRC);
        uint32_t r = file_rd_u32(b + FILE_BH_V2_OFF_RSV);

        if (r != 0u || c != file_blockhead_v2_crc(u, f)) {
            STFS_RET_CORRUPT();
        }
        if (next_blk != NULL) { *next_blk = 0u; }
        if (used != NULL) { *used = u; }
        if (flags != NULL) { *flags = f; }
        return STFS_OK;
    }
    if (next_blk != NULL) { *next_blk = file_rd_u32(b + STFS_META_FILE_BLOCK_OFF_NEXT); }
    if (used != NULL) { *used = file_rd_u32(b + STFS_META_FILE_BLOCK_OFF_USED); }
    if (flags != NULL) { *flags = file_rd_u32(b + STFS_META_FILE_BLOCK_OFF_FLAGS); }
    return STFS_OK;
}

/** 按 §5.14 逐字段写入文件头的可变量部分（magic/version 由 `filehead_init` 写）。 */
static void filehead_put_fields(uint8_t *payload, uint32_t flags, uint32_t block_kind,
                                stfs_cluster_t first_blk, uint32_t block_count)
{
    file_wr_u32(payload + STFS_META_FILE_OFF_FLAGS, flags);
    file_wr_u32(payload + STFS_META_FILE_OFF_BLOCK_KIND, block_kind);
    file_wr_u64(payload + STFS_META_FILE_OFF_FIRST_BLK, first_blk);       /* B8：地址域 u64 */
    file_wr_u32(payload + STFS_META_FILE_OFF_BLOCK_COUNT, block_count);
}

uint32_t stfs_meta_filehead_init(uint8_t *payload, uint32_t payload_cap)
{
    uint32_t i;
    if (payload == NULL || payload_cap < STFS_META_FILEHEAD_BYTES) {
        return 0u;
    }
    for (i = 0u; i < STFS_META_FILEHEAD_BYTES; i++) {
        payload[i] = 0u;
    }
    file_wr_u32(payload, STFS_META_FILE_MAGIC);
    file_wr_u32(payload + 4u, STFS_META_FILE_VERSION);
    return STFS_META_FILEHEAD_BYTES;
}

stfs_status_t stfs_meta_filehead_validate(const uint8_t *payload, uint32_t payload_len,
                                         stfs_meta_file_head_t *out)
{
    stfs_meta_file_head_t h;
    if (payload == NULL || out == NULL || payload_len < STFS_META_FILEHEAD_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    h.magic = file_rd_u32(payload);
    h.version = file_rd_u32(payload + 4u);
    h.flags = file_rd_u32(payload + STFS_META_FILE_OFF_FLAGS);
    h.block_kind = file_rd_u32(payload + STFS_META_FILE_OFF_BLOCK_KIND);
    h.first_blk = file_rd_u64(payload + STFS_META_FILE_OFF_FIRST_BLK);   /* B8：地址域 u64 */
    h.block_count = file_rd_u32(payload + STFS_META_FILE_OFF_BLOCK_COUNT);
    h.map_blk = file_rd_u64(payload + STFS_META_FILE_OFF_MAP_BLK);       /* B8：地址域 u64 */
    /* R1 v2：offset 28 现在是 `map_version`（原 reserved1 ⇒ 后向兼容 ✓） */
    h.map_version = file_rd_u32(payload + STFS_META_FILE_OFF_MAP_VERSION);
    if (h.magic != STFS_META_FILE_MAGIC || h.version != STFS_META_FILE_VERSION) {
        STFS_RET_CORRUPT();
    }
    /*
     * ★ 布局版本闸门（严进严出）：只接受本格式的三个已知档位
     *   （0 = 载荷内单块 / 1 = 位置映射 / 2 = pack 成员）。
     *   · **未知值 = 本格式的坏数据** ⇒ `CORRUPT`。单一格式、无兼容层：不为"我们不认识的布局"
     *     保留 `NOT_SUPPORTED`（那是"认识但暂不支持"的语义，等于承认存在第二格式；
     *     裁定「旧格式不存在」，2026-10-25）。仍然**明确拒绝**、绝不静默当 v1 —— 那会把
     *     "映射为权威"的卷按链解释，从而**读成错的内容** ✗；
     *   · 声明了头内映射，却又说数据在**对象载荷内**（`first_blk == 0`）⇒ 自相矛盾 ⇒ `CORRUPT` ✓。
     */
    if (h.map_version != STFS_META_FILE_MAP_VERSION_NONE &&
        h.map_version != STFS_META_FILE_MAP_VERSION_BLOCK &&
        h.map_version != STFS_META_FILE_MAP_VERSION_PACK) {
        STFS_RET_CORRUPT();
    }
    /*
     * ★ 批 R1-v1退役：**内嵌 `next_blk` 的数据链退役**（§H「不保留 V1/V2/V3」+
     *   §H.6「取其实，不存其形」："链/映射"的思想由**位置映射**承接，而"内嵌 next"
     *   这一**表示**退役）。
     *   `map_version == 0` 现在只允许"载荷内单块"（`first_blk == 0`，没有链）；
     *   一旦 `first_blk != 0` 却**没有位置映射**，那就是**旧 v1 链的字节**——本格式不存在旧版，
     *   这种头就是**坏数据** ⇒ `CORRUPT`（**不**报 `NOT_SUPPORTED`：那等于承认"存在一个我们
     *   认识的旧格式"，是兼容层分支；裁定「旧格式不存在」，2026-10-25）：
     *   响亮拒绝，**绝不静默按链解释** —— 旧表示把位置真相钉在占据者内部（违反 P1），
     *   且 70 分配器的跨会话重建**看不见**这条链（链不在主体表里）⇒ 会把仍在用的数据块
     *   当空闲发出去 ⇒ **数据丢失**（改前实测：v1 文件的数据块 `used=0 free=2`，
     *   随后的写入把它们覆盖掉）。**旧卷（v1 链）不再保证可读**，已在 README/FREEZE 登记。
     */
    if (h.map_version == STFS_META_FILE_MAP_VERSION_NONE && h.first_blk != 0u) {
        STFS_RET_CORRUPT();
    }
    if (h.map_version == STFS_META_FILE_MAP_VERSION_BLOCK) {
        if (h.first_blk == 0u || h.map_blk == 0u) {
            STFS_RET_CORRUPT();   /* v2：必须既有链首、又有映射块号（缺一即自相矛盾 ✓） */
        }
    } else if (h.map_version == STFS_META_FILE_MAP_VERSION_PACK) {
        /*
         * ★ B2 成员档：`first_blk` = **pack 首簇**（必须给出）且 `map_blk` **必须为 0**
         *   （成员的映射在 pack 行表里，自己不该再声明一个映射块）。缺/越 ⇒ CORRUPT ✓
         *   —— 与 BLOCK 档同一"严进"口径：自相矛盾的头绝不猜着读。
         */
        if (h.first_blk == 0u || h.map_blk != 0u) {
            STFS_RET_CORRUPT();
        }
    } else if (h.map_blk != 0u) {
        STFS_RET_CORRUPT();       /* 载荷内单块：不该声明映射块（否则是"半 v2"✗） */
    }
    /*
     * 结构自洽（**校验而不是覆盖**）：块种类与"入口指针/块数"必须互相说得通，
     * 否则读路径会拿着一个自相矛盾的头去走链 —— 那正是"静默读成空文件"的成因。
     */
    if (h.block_kind == 0u) {
        if (h.first_blk != 0u || h.block_count != 0u) {
            STFS_RET_CORRUPT();
        }
    } else if (h.block_kind == 1u) {
        if (h.first_blk == 0u) {
            if (h.block_count != 1u) {
                STFS_RET_CORRUPT();   /* 载荷内布局只有一块 */
            }
        } else if (h.block_count == 0u) {
            STFS_RET_CORRUPT();       /* 有首块却报 0 块 */
        }
    } else {
        STFS_RET_CORRUPT();           /* 未定义的块种类 ⇒ 不猜 */
    }
    *out = h;
    return STFS_OK;
}

/* ==========================================================================
 * 0b. 独立簇块链的读写原语（全部经包 30 的**字节范围** IO，零动态分配）
 *
 * 为什么用字节范围 IO 而不是 `stfs_st_cluster_write`（整簇）：块头只有 16 B、数据块
 * 又必须按"文件偏移 → 块内偏移"分片拼装（一次写还要保留未覆盖的旧内容），整簇缓冲
 * 会要求一个 `payload_bytes` 大的运行期缓冲 —— 那与 INV-2（零动态分配、缓冲由调用方
 * 提供）冲突。30 的字节范围 IO 自带读-改-写与簇头 CRC 重封（storage.c `st_write_range`
 * → `st_write_cluster_span` → `stfs_st_cluster_seal`），因此**不丢任何簇头校验**。
 * ========================================================================== */

/** 簇号是否落在本卷数据区内（0 = "无对象/无块"哨兵，与包 40 既有约定一致）。 */
static uint32_t file_cluster_ok(const stfs_meta_context_t *ctx, stfs_cluster_t cluster)
{
    return (cluster != 0u && (uint64_t)cluster < ctx->storage.cluster_count) ? 1u : 0u;
}

/**
 * 链上某簇是否**确实已分配**。
 *
 * 只有在宿主装了 `query_states` 时才查（包 70 的簇状态是本层唯一的权威来源）；未装时
 * **不猜**成"空闲"也不猜成"占用"，只退回结构判据 —— 与 `stfs_meta_alloc_query_states`
 * 的同一取向（不假装知道）。
 */
static stfs_status_t file_cluster_allocated(const stfs_meta_context_t *ctx, stfs_cluster_t cluster)
{
    uint8_t state = 0u;

    if (ctx->host.query_states == NULL) {
        return STFS_OK;
    }
    if (ctx->host.query_states(ctx->host.cookie, cluster, 1u, &state) != STFS_OK) {
        return STFS_OK;   /* 查不到 ⇒ 不作为判据（不把"不知道"当成"坏"） */
    }
    /* 2 = USED（与包 70 `stfs_cluster_state_t` 同值，见 meta.h 的回调注释）。 */
    return (state == 2u) ? STFS_OK : STFS_CORRUPT_CODE();
}

static stfs_status_t file_block_io(stfs_meta_context_t *ctx, stfs_cluster_t cluster, uint32_t intra,
                                   uint32_t len, uint8_t *dst, const uint8_t *src,
                                   uint32_t verify)
{
    stfs_st_io_options_t io;
    stfs_st_io_result_t res;
    uint64_t off;

    if (len == 0u) {
        return STFS_OK;
    }
    off = (uint64_t)cluster * (uint64_t)ctx->payload_bytes + (uint64_t)intra;
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    io.offset = off;
    io.length = len;
    io.buf = (src != NULL) ? (uint8_t *)(uintptr_t)src : dst;
    io.buf_len = len;
    io.verify = verify;
    io.purpose = (uint32_t)STFS_ST_PURPOSE_NORMAL;
    io.account_bytes = 0u;   /* 新分配已在 stfs_meta_alloc_clusters 里过闸门，不重复计 */
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    if (src != NULL) {
        return stfs_st_write(ctx->storage_handle, &io, &res);
    }
    return stfs_st_read(ctx->storage_handle, &io, &res);
}

/**
 * 读一个块的块头（含 30 层簇头 CRC32C 校验；v2 还含**块头自校验 CRC32C**）。
 *
 * `layout` 必须由调用方按**文件头的 `map_version`** 给出（`FILE_BH_V1` / `FILE_BH_V2`）——
 * 本函数**不嗅探**：同一份 16 B 在两种布局下字段位置不同，猜错就会把 `used` 当簇号解释 ✓。
 */
static stfs_status_t file_block_read_hdr(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                        uint32_t layout, uint32_t *next_blk, uint32_t *used,
                                        uint32_t *flags)
{
    uint8_t hdr[STFS_META_FILE_BLOCKHEAD_BYTES];
    stfs_status_t rc;

    rc = file_block_io(ctx, cluster, 0u, STFS_META_FILE_BLOCKHEAD_BYTES, hdr, NULL,
                       (uint32_t)STFS_VERIFY_CRC32C);
    if (rc != STFS_OK) {
        return rc;
    }
    return file_blockhead_get(hdr, layout, next_blk, used, flags);
}

/*
 * 批 R1-v1退役：`file_chain_validate()`（v1 内嵌链的 7 条判据）已**删除** ——
 *   那些判据的**思想**（指针域内 / 已分配 / used≤cap / 非末块满 / Σused≥size）
 *   一条不丢地由 `file_map_validate()` 承接（位置映射是块序的唯一真相），
 *   并且**多了**块头自校验 CRC32C 那条（判据只增不减 ✓）。
 *   "没有映射的独立簇"在 `stfs_meta_filehead_validate` 就被 `CORRUPT` 拒掉 ⇒
 *   本文件不再有任何"按 next_blk 走链"的读/写/校验路径。
 */

/*
 * ★ R1b 崩溃窗口的闭合点（T6）：v2（`map_version == 1`）读路径**以位置映射为权威**。
 *
 * 为什么必须这样：链是**单向**的，"把新块接在旧末块之后"只能**就地**改写旧末块的 `next`；
 * 而判据⑥（末块 `next == 0`）在 v1 下是对的（链就是唯一真相），在 v2 下却会**误判**：
 * 纯追加快路崩在"旧末块 next 已改、新头尚未提交"的窗口内时，重新挂载走的是**已提交的旧头 +
 * 旧映射**（两者都完整），可链上的末块 next 已指向新块 ⇒ v1 判据会把它判成 CORRUPT ⇒
 * 文件读不出来 ✗（fail-closed 不吐错数据，但对用户等于丢文件）。
 *
 * 所以：**位置真相在映射里**（P1）⇒ 块序与容量的判据都由映射给出，链只作交叉校验；
 * 末块的 `next` **不再是判据**（它正是"接新块"要就地改写的那一个字段）。
 * 批 R1-v1退役后 `file_chain_validate()` 已删除 ⇒ 判据**没有变松**：它守的那几条由
 * `file_map_validate()` 承接（并多了块头自校验 CRC32C），而"没有映射的独立簇"在头闸门即被拒。
 *
 * 前向声明：映射的读/校验定义在文件后段的映射编解码之后，而读游标要用它 ⇒ 先声明。
 */
static uint32_t file_head_is_v2(const stfs_meta_file_head_t *fh)
{
    return (fh->map_version == STFS_META_FILE_MAP_VERSION_BLOCK && fh->map_blk != 0u) ? 1u : 0u;
}
static stfs_status_t file_map_load(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                   stfs_cluster_t *first, uint32_t *len, uint32_t *out_n);
/* ★ B1（段表链化）读侧：链感知装载器（沿整条链装进 cap 项缓冲；见其定义处的说明） */
static stfs_status_t file_map_load_all(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                       uint64_t block_count,
                                       stfs_cluster_t *first, uint32_t *len, uint32_t cap,
                                       uint32_t *out_n);
static stfs_status_t file_map_validate(stfs_meta_context_t *ctx,
                                       const stfs_meta_file_head_t *fh,
                                       const stfs_cluster_t *first, const uint32_t *len,
                                       uint32_t n, uint64_t size, uint32_t check_alloc);

/*
 * ★ B1（段表链化）：段表链的**段数上界**（本文件私有记账上界）。
 *   定义在此处（早于 `file_reader_t`）是因为**读侧**游标的段表缓冲要按它定尺寸；完整理由
 *   （为什么是 256、与写路径 `file_alloc_blocks` 的编译期耦合）见下文
 *   "★ 编译期耦合（B1 段表链化改写，2026-10-10）" 一段。
 */
#define FILE_CHAIN_MAX_SEGS 256u

/* ★ 批 1-①（2026-12-02）：映射校验/装载的**比例化**参数 —— 一处定义、两处使用。
 *   调用方用 file_map_range_of() 算范围，校验与装载都只覆盖该范围。
 *   病因：原先无条件校验整条链 ⇒ 成本 ∝ 文件大小而与本次请求长度无关
 *        （实测：64 MiB 文件读 4 KiB = 511 次 128 KiB 批读 / 67.7 MB）。
 *   最小比例（MIN_BLOCKS）保证「简化」不是「删掉校验」：读 1 字节也至少覆盖 8 块。
 */
#define FILE_MAP_RANGE_K_NUM       1u   /* 增益 k = NUM/DEN；默认 1.0 = 覆盖范围不多不少 */
#define FILE_MAP_RANGE_K_DEN       1u
#define FILE_MAP_RANGE_MIN_BLOCKS  8u   /* 最小比例：块 */
/*
 * 批数据写的单批上限（簇）——唯一权威。
 *
 * 为什么要有这个符号：两处批写分支把 maxb 夹到 64（一次设备写最多 64 簇 = 256 KiB），
 * 而块头数组原先按 8 写死（heads[8u * BLOCKHEAD]）。于是只要调用方给了 >= 32 KiB 的
 * io_scratch（maxb 会 > 8）且一次要 >= 9 簇，循环就把第 9 个块头写到数组之外 —— 栈越界。
 * 这条路径在今天之前是死路径（驱动从不给 io_scratch ⇒ maxb=0 ⇒ 永不进入），
 * 所以既有测试全绿、缺陷潜伏。夹取与数组必须由同一个符号约束，不许各写一遍。
 */
#define FILE_IO_BATCH_MAX 32u   /* 32 簇 = 128 KiB/次设备写；再大会顶破 2 KiB 内核栈帧上限
                                 * （[stack] 判据：file_append_fast_impl 栈帧 <= 2048 B，
                                 *   块头数组每加 8 簇就是 +64 B，这不是可以随手调大的数） */
#define FILE_MAP_SHARD_LOAD_CAP 128u   /* 装载器每块上限：必须等于盘上单块容量 */
/* 诊断出口（默认 0）：宿主工具把最近一次映射段数/分支读走再打印。
 * 40 包是 freestanding（无 stdio），所以只写全局，不在本包内 printf。 */
unsigned stfs_debug_mapseg_n = 0u;
/* ★负对照开关（默认 0，仅宿主工具用 STFS_FORCE_ARENA=1 打开）：把 >2 段也送进 arena 分支，
 * 用来证明 7994153 修的那条路径**真的能跑**（正常盘段数离 256 差两个数量级）。 */
int stfs_debug_force_arena = 0;
/* ★append 快路的现场（write#1 崩溃定位用）：旧映射段数 / 新增块数 / 新增段数 / 合并后段数 / 是否走快路 */
unsigned stfs_debug_append_mn = 0u;
unsigned stfs_debug_append_nnew = 0u;
unsigned stfs_debug_append_nseg = 0u;
unsigned stfs_debug_append_nn = 0u;
unsigned stfs_debug_append_applied = 0u;
const char *stfs_debug_site = "init";
/*
 * 写后计数校验的**印记**（2026-11-13，§K-1b）：计划写 N 块 / 实际可读 N' 块 / 首个缺失块号。
 * 为什么要有全局：失败一旦发生，"哪一批、差几块、从哪一块开始缺"是排障的**唯一线索**；
 * 只报一个 CORRUPT 等于又开一轮黑盒（本缺陷已经黑了两轮）。
 */
unsigned stfs_debug_wc_plan = 0u;
unsigned stfs_debug_wc_committed = 0u;
unsigned long long stfs_debug_wc_first_missing = 0u;
/*
 * §K-1b 每次校验时**它回读了哪一块** —— 只写不清（与 wc_first_missing 的“失败时才非零”语义分开）。
 * 存在的理由：用例需要“被测代码自报的 lastb”做注入点；靠从写轨迹反推会差一位（2026-11-13 两次量错的根）。
 */
unsigned long long stfs_debug_k1b_lastb = 0u;
/* 装置取证：静默退让那一步拿到的 rc（判“良性 / 必须上浮”用）。 */
int stfs_debug_bail_rc = 0;
unsigned stfs_debug_mapseg_branch = 0u;   /* 0=stack(≤256), 1=arena(>256) */

/** 顺序读游标：一次初始化后按文件偏移顺序读取旧内容（写路径要"保留未覆盖的旧字节"）。 */
typedef struct file_reader {
    stfs_meta_context_t *ctx;
    uint32_t mode;            /* 0 = 载荷内布局；1 = 独立簇块链（v1 走 next）；2 = 位置映射（v2 权威）；
                               * 3 = **pack 成员**（B2 步骤 4：数据住在共享 pack 的一个槽里） */
    const uint8_t *payload;
    uint32_t payload_len;
    uint32_t cap;
    stfs_cluster_t cur_blk;
    uint32_t cur_index;
    uint64_t cur_off;
    uint32_t cur_used;
    uint32_t cur_next;        /* **仅 v1**（走链）用；v2 块头没有 next 字段（T12 物理删除 ✓） */
    uint32_t chain_count;
    /* v2：位置映射 = 权威的块序（段表按物理邻接合并；段内块号 = 首簇 + 下标） */
    stfs_cluster_t map_first[FILE_CHAIN_MAX_SEGS];
    uint32_t map_len[FILE_CHAIN_MAX_SEGS];
    uint32_t map_n;
    uint32_t map_run;         /* 当前段下标 */
    uint32_t map_left;        /* 当前段内**含当前块**还剩几块 */
    /*
     * ★ B2（步骤 4）**pack 成员**（`mode == 3`）：块序真相**不在本文件里** ——
     *   成员档不持有数据簇，数据住在**共享 pack 对象**的一个槽里，长度权威是 pack
     *   成员表行的 `data_len`（不是本文件的映射、也不是槽内 16 B 块头的 `used`）。
     *   `pack` 指向 `ctx->obj_scratch` 里**已整包校验过**的镜像（`stfs_meta_pack_load()`）
     *   ⇒ 三者在同一次读请求内必须一直有效（读路径不再读盘、也不再冲掉 `obj_scratch`）。
     */
    const uint8_t *pack;      /* 整包镜像首字节（含 72 B 对象头） */
    uint32_t pack_base;       /* 成员数据在 `pack` 内的首字节（= 行 slot_off + 16） */
    uint32_t pack_len;        /* 成员数据长度（**权威** = 行 `data_len`） */
    uint32_t pack_gap;        /* 槽末增长空隙（步骤 5 的追加写先吃它；本步只如实带出） */
} file_reader_t;

static stfs_status_t file_reader_advance(file_reader_t *rd)
{
    stfs_status_t rc;

    if (rd->mode == 2u) {
        /*
         * ★ v2：**按映射前进**（位置为权威 ✓），不再读 next —— 末块的 next 可能正指向
         *   "追加快路刚写好、尚未提交"的新块（崩溃窗口），跟着它走会越出 block_count ✗。
         */
        if (rd->map_left > 1u) {
            rd->map_left -= 1u;
            rd->cur_blk += 1u;                    /* 同一段内 ⇒ 物理紧邻 ✓ */
        } else {
            rd->map_run += 1u;
            if (rd->map_run >= rd->map_n) {
                STFS_RET_CORRUPT();          /* 映射段已用完却还要前进 */
            }
            rd->cur_blk = rd->map_first[rd->map_run];
            rd->map_left = rd->map_len[rd->map_run];
        }
        rd->cur_index += 1u;
        rd->cur_off += (uint64_t)rd->cur_used;
        if (rd->cur_index >= rd->chain_count) {
            STFS_RET_CORRUPT();              /* 越过声明的块数 */
        }
        rc = file_block_read_hdr(rd->ctx, rd->cur_blk, FILE_BH_V2, NULL, &rd->cur_used, NULL);
        if (rc != STFS_OK) {
            return rc;
        }
        if (rd->cur_used > rd->cap) {
            STFS_RET_CORRUPT();
        }
        return STFS_OK;
    }
    /* 批 R1-v1退役：mode == 1（内嵌链）已删除。B2 步骤 4 之后 mode 有 0（载荷内单块）、
     * 2（位置映射）与 3（pack 成员），而 **3 不需要"前进"** —— 成员数据是一段**连续**字节，
     * `file_reader_avail/read` 直接在 `pack_base + off` 上取值/取字节，没有下一块可走
     * ⇒ 走到本函数即 mode 非法（或有人在 mode 3 上调了 advance）⇒ 如实拒（不猜）。 */
    STFS_RET_CORRUPT();
}

/** 用已校验过的文件头建立读游标（`payload` 是该文件对象的载荷缓冲）。 */
static stfs_status_t file_reader_init(stfs_meta_context_t *ctx, const uint8_t *payload,
                                     uint32_t payload_len, const stfs_meta_file_head_t *fh,
                                     file_reader_t *rd)
{
    memset(rd, 0, sizeof(*rd));
    rd->ctx = ctx;
    rd->cap = file_block_cap(ctx);
    rd->payload = payload;
    rd->payload_len = payload_len;
    if (fh->first_blk == 0u) {
        rd->mode = 0u;
        return STFS_OK;
    }
    rd->chain_count = fh->block_count;
    if (file_head_is_v2(fh) != 0u) {
        /*
         * ★ v2：读游标**由映射驱动**（位置真相在映射里 ✓ = P1）—— 链只作交叉校验，末块 next
         *   不参与定位 ⇒ R1b 崩溃窗口内"旧头 + 旧映射"仍能读完**旧内容** ✓（这就是闭合）。
         * ★ B1（段表链化）读侧（2026-10-11）：改用**链感知装载器** `file_map_load_all` —— 它把
         *   `fh->block_count` 当遍历上界 ⇒ 沿**整条链**装进 `rd->map_first/map_len`（容量
         *   `FILE_CHAIN_MAX_SEGS`），并在途中过判据 C/D/E/F ⇒ >128 段的文件**读得回来** ✓。
         *   装不下（链长 > 容量）时它如实返回 `BUFFER_TOO_SMALL`（绝不静默截断 ✗）。
         */
        stfs_status_t rc = file_map_load_all(ctx, fh->map_blk, fh->block_count,
                                             rd->map_first, rd->map_len,
                                             (uint32_t)FILE_CHAIN_MAX_SEGS, &rd->map_n);

        if (rc != STFS_OK) {
            return rc;
        }
        if (rd->map_n == 0u || rd->map_first[0] != fh->first_blk) {
            STFS_RET_CORRUPT();              /* 映射与头不自洽 ⇒ 拒（不猜） */
        }
        rd->mode = 2u;
        rd->cur_blk = rd->map_first[0];
        rd->cur_index = 0u;
        rd->cur_off = 0u;
        rd->map_run = 0u;
        rd->map_left = rd->map_len[0];
        rc = file_block_read_hdr(ctx, rd->cur_blk, FILE_BH_V2, NULL, &rd->cur_used, NULL);
        if (rc != STFS_OK) {
            return rc;
        }
        if (rd->cur_used > rd->cap) {
            STFS_RET_CORRUPT();
        }
        return STFS_OK;
    }
    /* 批 R1-v1退役：能到这里的 `first_blk != 0` 文件必有位置映射（头闸门保证）⇒
     * 上面 mode == 2 那条路已经返回；走到这里即头/映射自相矛盾 ⇒ 如实拒。 */
    STFS_RET_CORRUPT();
}

/**
 * ★ B2（小文件合并）· 步骤 4：**pack 成员**的读游标（`mode == 3`）。
 *
 * 与 mode 2 的**根本差别**：mode 2 的文件"自己持有块序"（位置映射在 `map_blk` 里）；
 *   pack 成员**不持有任何数据簇** —— 它的数据住在**共享的 pack 对象**里的一个槽中，
 *   块序与长度的真相在 **pack 的成员表行**（`row.data_len` / `row.blocks`）。
 *
 * 三条判据（全部取自盘上，缺一条即拒，**不猜**）：
 *   ① 头形制：`map_version == PACK(2)`、`map_blk == 0`（pack 成员**没有**自己的映射块 ——
 *      还带着 `map_blk` 就是自相矛盾）、`first_blk != 0`（= pack 首簇）、`block_count != 0`；
 *   ② 整包自洽：`stfs_meta_pack_load()`（逐簇簇头 CRC + 对象头 CRC + 容器头判据 + **全部**行
 *      CRC）。它只认"32 簇 + 长度恰好 = 满载荷空间 − 对象头"的**规范** pack
 *      ⇒ 半个 pack / 别种对象**进不来**（不必在这里再抄一遍几何）；
 *   ③ 成员在场且自洽：`stfs_meta_pack_locate_in_rows()` 按 `file_id` 定位（**找不到 =
 *      `NOT_FOUND`，原样上浮** —— 查无此人 ≠ 结构坏了）；再交叉核 `row.blocks ==
 *      fh->block_count`（行与成员档各自声明的块数必须同口）。
 *
 * **刻意不核 `row.gen`**：相 B 换版时 `filehead_put_fields()` 会 CoW 成员对象 ⇒ 成员的对象
 *   世代在行写定**之后**还会变；拿它当读路径判据会把**正常**的成员判成坏。行里的 `gen` 是
 *   "收纳那一刻的世代"，只用于"枚举 → 换版"之间的冲突检测，**不是**读路径的权威。
 *
 * 数据区坐标：`pack + row.slot_off + 16（成员块头）`，长度 = `row.data_len`。
 *   `slot_off` **直接是对象镜像下标**（提案 §14.1：`[0,72)` 是对象头，载荷空间偏移 ==
 *   `obj_scratch` 下标 ⇒ 不必再加减 72）；这条坐标由 `file_pack_member_span()`**唯一**推导，
 *   与组装器 `stfs_meta_pack_image_build()` 落数据用的是**同一个函数**（读侧不另立一套）——
 *   早前两侧各自写 `+72` 是错的：数据会整体后移 72 字节、越出自己声明的槽区（末成员还越出
 *   镜像缓冲）；坐标归位后，槽区与数据区**同一坐标**，越界一律在那一处被折出来 ⇒ `CORRUPT`。
 *
 * 槽内那个 16 B 块头：相 A 组装时**只有数据区被填**（回调拿到的是 `数据首字节`）⇒ 块头此刻
 *   是零。本步骤的读**不依赖它**（长度权威 = 行 `data_len`）；它的落定属于步骤 5（成员追加/截断）。
 */
static stfs_status_t file_reader_init_pack(stfs_meta_context_t *ctx,
                                          const stfs_meta_file_head_t *fh, uint64_t file_id,
                                          file_reader_t *rd)
{
    const uint8_t *content = NULL;
    stfs_meta_table_head_t th;
    stfs_meta_pack_row_t row;
    uint64_t end_off;
    stfs_status_t rc;

    if (ctx == NULL || fh == NULL || rd == NULL || file_id == 0u) {
        return STFS_ERR_INVALID_ARG;   /* `file_id` = 成员身份（= `slot->subject.a`），必填 */
    }
    if (ctx->obj_scratch == NULL) {
        /* 整包必须一次装进对象缓冲；没有缓冲就**如实拒**（绝不逐簇偷偷读成半个 pack） */
        return STFS_ERR_INVALID_HANDLE;
    }
    if (fh->map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_PACK || fh->map_blk != 0u ||
        fh->first_blk == 0u || fh->block_count == 0u) {
        STFS_RET_CORRUPT();       /* 自称 pack 成员却缺件 / 还带映射块 ⇒ 拒（不猜成别的形制） */
    }
    rc = stfs_meta_pack_load(ctx, fh->first_blk, NULL, &content, &th);
    if (rc != STFS_OK) {
        return rc;                     /* 整包任何一处坏 ⇒ 原样红（不"尽量读"） */
    }
    rc = stfs_meta_pack_locate_in_rows(content + STFS_META_PACK_ROW0_OFF, th.count,
                                       ctx->payload_bytes, file_id, &row);
    if (rc != STFS_OK) {
        return rc;                     /* NOT_FOUND 原样上浮：成员不在这个 pack 里 */
    }
    if (row.blocks != fh->block_count) {
        STFS_RET_CORRUPT();       /* 行与成员档对"几块"各说各话 ⇒ 红（不挑一个信） */
    }
    rc = file_pack_member_span(ctx->payload_bytes, row.slot_off, row.data_len, &end_off);
    if (rc != STFS_OK) {
        return rc;                     /* 数据区间越出载荷空间 ⇒ 红（绝不越界读缓冲） */
    }
    (void)memset(rd, 0, sizeof(*rd));
    rd->ctx = ctx;
    rd->cap = file_block_cap(ctx);
    rd->mode = 3u;
    rd->pack = content;
    rd->pack_base = (uint32_t)end_off;   /* = slot_off + 16（唯一折算点给出的规范偏移） */
    rd->pack_len = row.data_len;
    rd->pack_gap = row.gap_bytes;
    rd->cur_used = row.data_len;       /* 让 `cur_used` 与成员长度同口（本 mode 不用它走链） */
    rd->cur_off = 0u;
    return STFS_OK;
}

/**
 * ★ B2 步骤 5-α：**读游标初始化的唯一分派点**（按文件头声明的形制选 reader）。
 *
 * 为什么必须只有这一处：步骤 5 之前，"写/截断路径读旧内容"（file_data_relayout）与"收纳器读
 *   成员内容"（file_pack_fill_member）各自调用 file_reader_init()；而成员档（map_version = PACK）
 *   的数据**不在自己的链上**，在 pack 的成员表里 ⇒ 它必须走 file_reader_init_pack()。分派若写两遍，
 *   迟早有一处忘记（症状：把 pack 首簇当自己的链首读 ⇒ 读出邻居成员的数据 ✗，而且是**静默**的）。
 *   故分派与 file_head_is_v2() / file_reader_init() 的形制判定同一个形状：看不出形制就红。
 *
 * file_id = 成员身份（= slot->subject.a）；只有 PACK 形制用它，其余形制忽略。
 * 非 PACK 形制**完全等价于** file_reader_init()（同一实现，不是复制品）。
 */
static stfs_status_t file_reader_init_any(stfs_meta_context_t *ctx, const uint8_t *payload,
                                          uint32_t payload_len,
                                          const stfs_meta_file_head_t *fh, uint64_t file_id,
                                          file_reader_t *rd)
{
    if (fh == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (fh->map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK) {
        return file_reader_init_pack(ctx, fh, file_id, rd);
    }
    return file_reader_init(ctx, payload, payload_len, fh, rd);
}

/**
 * 把游标推进到覆盖 `off` 的块，并返回"从 `off` 起当前块还能给出多少字节"。
 *
 * 读路径（分段填充）与写路径（保留未覆盖的旧字节）都用它定块边界，**只有这一处**
 * 负责"文件偏移 → 块"的换算，避免两处各自解释 `used` 而漂移。
 */
static stfs_status_t file_reader_avail(file_reader_t *rd, uint64_t off, uint64_t *out_avail)
{
    if (rd->mode == 0u) {
        uint64_t avail = (rd->payload_len > (STFS_META_FILEHEAD_BYTES +
                                             STFS_META_FILE_BLOCKHEAD_BYTES))
                             ? (uint64_t)(rd->payload_len - STFS_META_FILEHEAD_BYTES -
                                          STFS_META_FILE_BLOCKHEAD_BYTES)
                             : 0u;
        if (off >= avail) {
            STFS_RET_CORRUPT();   /* 载荷内布局装不下请求范围 ⇒ 头/尺寸自相矛盾 */
        }
        *out_avail = avail - off;
        return STFS_OK;
    }
    if (rd->mode == 3u) {
        /*
         * ★ pack 成员：长度权威 = **行 `data_len`**（不是调用方给的 `size_bytes`、也不是槽内
         *   16 B 块头的 `used`）—— 调用方尺寸大于成员数据时，下面返回 0 会让上层的
         *   "链上已无可用字节 ⇒ CORRUPT" 那条既有路径如实开火（**不静默短读**）。
         */
        if (off >= (uint64_t)rd->pack_len) {
            STFS_RET_CORRUPT();   /* 越过成员数据末界 ⇒ 行/头自相矛盾，如实拒 */
        }
        *out_avail = (uint64_t)rd->pack_len - off;
        return STFS_OK;
    }
    if (off < rd->cur_off) {
        STFS_RET_CORRUPT();       /* 游标只前进；回退说明调用方语义错，不静默重扫 */
    }
    while (off >= rd->cur_off + (uint64_t)rd->cur_used) {
        stfs_status_t rc = file_reader_advance(rd);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    *out_avail = (uint64_t)rd->cur_used - (off - rd->cur_off);
    return STFS_OK;
}

static stfs_status_t file_reader_read(file_reader_t *rd, uint64_t off, uint32_t len,
                                     uint8_t *dst)
{
    uint64_t avail = 0u;
    stfs_status_t rc;

    if (len == 0u) {
        return STFS_OK;
    }
    rc = file_reader_avail(rd, off, &avail);
    if (rc != STFS_OK) {
        return rc;
    }
    if ((uint64_t)len > avail) {
        STFS_RET_CORRUPT();       /* 跨块请求：调用方必须按块边界分片（本函数不跨块） */
    }
    if (rd->mode == 0u) {
        memcpy(dst, rd->payload + STFS_META_FILEHEAD_BYTES + STFS_META_FILE_BLOCKHEAD_BYTES +
                        (size_t)off, (size_t)len);
        return STFS_OK;
    }
    if (rd->mode == 3u) {
        /* pack 成员：镜像已在 `file_reader_init_pack()` 里整包校验过 ⇒ 这里只搬字节，
         * **不再读盘**（也就不会冲掉 `obj_scratch` 里那份镜像）。 */
        (void)memcpy(dst, rd->pack + rd->pack_base + (size_t)off, (size_t)len);
        return STFS_OK;
    }
    return file_block_io(rd->ctx, rd->cur_blk,
                         STFS_META_FILE_BLOCKHEAD_BYTES + (uint32_t)(off - rd->cur_off), len, dst,
                         NULL, (uint32_t)STFS_VERIFY_CRC32C);
}

/*
 * 批 R1-v1退役：`file_chain_release()`（按内嵌 `next_blk` 逐簇释放旧链）已**删除** ——
 *   旧版本的释放只有一条路：`file_map_release()`（按**旧映射**释放数据块 + 映射块，
 *   位置的权威表述在映射里 ✓）。没有第二份"顺链走"的实现可漂移。
 */

/* ==========================================================================
 * 0c. **物理连续性优先**的块链写入（开发包《工作指令 · 大文件分块存储》追加要求）
 *
 * 用户的硬要求（原文）："跨块大文件物理上应当保持一定的连续性（别读一个文件让磁头来回
 * 大动作好几次）"，且"**整块申请优先** …… **禁止**一簇一簇地要"。
 *
 * 本实现把这条落成**两条可执行纪律**：
 *   ① 第一步就按文件长度**一次性**申请连续 `nblocks` 簇（`host.alloc_clusters` 的既有
 *      契约本就是"分配**连续** count 个簇"，见 meta.h §2 的回调注释）；
 *   ② 只有整体失败（`NO_SPACE`）才退化，退化时**仍有两条硬性约束**：
 *      · 每次申请量退半，于是每段都是"当时能拿到的最大连续段"；
 *      · 但退化重试对**同一段**最多 64 次 ⇒ 单次请求量至多降到 `max(1, nblocks/2^64)`，
 *        实际是"能整段最好、退也只退到大段"，**不会退化成随机的单簇散布**。
 *      拿不到更大段的唯一原因是分配器确实没有更大空洞 —— 此时如实记录成多段。
 *
 * 由此得到的盘上形态：空卷上写单文件 = **1 段**（一次申请全中）；删除中间文件后再写 =
 * 段数 = "当时可达的最大空洞数"，而不是"块数"。段数经 `STFS_META_IOCTL_FILE_EXTENTS` 可测。
 *
 * 为什么"逐段记下来"而不是"失败时顺着指针回收"：分配阶段链头还没写全，顺着 `next_blk`
 * 走可能有野指针。逐段记账（`seg[]`）使失败路径只释放**确实属于本事务、且首簇已知**的区间，
 * 与 `file_chain_release` 的"指针可信"前提解耦。
 * ========================================================================== */

/** 分配退化时**单个 extent 段**的记账（首簇 + 簇数）。 */
/**
 * ★ 编译期耦合（B1 段表链化改写，2026-10-10）：本上限是**上游可达段数的真实上界** ——
 * 本文件每个公开写路径都以 `FILE_CHAIN_MAX_SEGS` 调 `file_alloc_blocks()`，而该函数在
 * `nseg >= seg_cap` 时归还本段并如实失败（见 `file_alloc_blocks` 的 `nseg >= seg_cap` 分支）
 * ⇒ `nseg ≤ 256`。
 *
 * 为什么取 256（= 2 × `STFS_META_MAP_MAX_RUNS`，最小充分值）：
 *   · 链化后 128 只是**切片粒度**、不再是容量上限（`file_map_chain_emit` 按 128 切片串链）
 *     ⇒ 上游段数上界必须**大于** 128，否则多分片那一档结构性不可达（那正是本次拆掉的墙）。
 *   · 256 是能打开 >128 档的**最小 2 的幂**，恰好 = **2 个分片**；又与 `file_alloc_blocks`
 *     的 2 的幂几何退化梯级（…,128,256）同构 ⇒ 不引入非对齐算术、不留"看着可达其实不可达"的缝。
 *   · 栈代价有界：本常量给 `file.c` 的段表数组定尺寸（`file_chain_seg_t` = 16 B/段）⇒ 256 时
 *     单数组 4 KiB，最坏一组写路径帧增长 ≈ 5~6 KiB（宿主与 UEFI 的栈预算内）。
 *   · **不**取 336/1024+：336 是"单个映射块的容器算术上限"，链化后**无意义**；再往上只白费栈，
 *     而分配器退化下限 `FILE_CHAIN_MIN_WANT`(32) 已把"每段至少 32 簇"钉住。
 *
 * ★ 原断言 `STFS_META_MAP_MAX_RUNS >= FILE_CHAIN_MAX_SEGS` 编码的正是**本次要拆的那堵墙**
 *   （"一个映射块必须装得下整条段表"）⇒ 链化后它既不成立、也不该成立（留着就等于把 128 重新
 *   变回容量墙）。改成**反向耦合**：上游段数上界至少要有**一个分片**那么大 —— 否则"≤128 段
 *   恰好 1 块"这一档与"非末片恰 128 段"的切片规则都没有可落地的输入。两者仍钉在编译期：
 *   本常量被改小到 < `STFS_META_MAP_MAX_RUNS` 就红。
 *   放在本文件是因为它是**唯一**同时看得见这两个符号的地方（`FILE_CHAIN_MAX_SEGS` 是本文件私有的
 *   记账上界，`STFS_META_MAP_MAX_RUNS` 来自包内 `meta.h`）。
 */
STFS_STATIC_ASSERT(FILE_CHAIN_MAX_SEGS >= STFS_META_MAP_MAX_RUNS,
                   "FILE_CHAIN_MAX_SEGS 不得小于 STFS_META_MAP_MAX_RUNS"
                   "（上游段数上界至少要覆盖一个映射分片）");
/**
 * 退化时的**请求量下限**（簇）。
 *
 * 为什么要有下限：若允许一直降到 1，那么"卷里全是小空洞"时会变成"一簇一簇地要" ——
 * 正是开发包追加要求**明令禁止**的形态（每条链指针一次磁头大动作）。
 * 取 32 的目的不是"要够 32"，而是把**段数上界**钉在 `nblocks/32` 量级：
 * 1 MiB 文件（≈ 257 块）在最坏情况下也只有 ~8 段，而不是 257 段。
 * 下限以下的碎空洞**不再榨取** —— 那种空间留给包 70 的 `compact`，不在这里铺碎文件。
 */
#define FILE_CHAIN_MIN_WANT 32u
/* 退化试探的**硬上界**：本循环必须严格下降 + 有界，绝不允许无限自旋。 */
#define FILE_CHAIN_DEGRADE_MAX_STEPS 64u

typedef struct file_chain_seg {
    stfs_cluster_t first;
    uint32_t count;
} file_chain_seg_t;

/* 前向声明：`file_chain_write` 需要在块链数据填充路径（本文件后段）之前调用它。 */
static stfs_status_t file_block_fill(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                    uint64_t block_off, uint32_t used, uint64_t write_off,
                                    const uint8_t *write_base, uint64_t write_len,
                                    uint64_t old_size, const uint8_t *blockhead, file_reader_t *rd);

/**
 * 退化请求量序列：`n` → 不大于 `n/2` 的**最大 2 的幂**（直至 `FILE_CHAIN_MIN_WANT` 封顶）。
 *
 * 为什么要"几何下降"而不是"把失败的请求量减半再试"：后者在"需要 100 块、最大空洞恰好
 * 只有 63 块"时会先试 50（白失败一次）再试 25…… 把一次大分配拆成 3~4 段。
 * 几何下降让每次探测的请求量都落在可利用量附近，于是**首段最大、段数 ~ O(log n)**。
 * 两者都满足"每段尽量大"，但几何下降的探测次数与段数都更少 —— 这正是 HDD 想要的形态。
 */
static uint32_t file_chain_next_want(uint32_t n)
{
    uint32_t p = 1u;

    if (n <= FILE_CHAIN_MIN_WANT) {
        return FILE_CHAIN_MIN_WANT;   /* 调用方在本档之前就 break，不参与下降 */
    }
    while (p <= n / 2u) {
        p <<= 1;
    }
    if (p >= n) {
        /*
         * ★ 死循环根因修正：`n` **本身是 2 的幂**时，上面的循环把 `p` 停在 `n`，
         *   于是旧实现 `return (p <= n) ? p : n` 返回**原值** ⇒ `file_chain_write`
         *   的"失败就下降"不变量是假的 ⇒ `alloc(1024)` 一直失败、`level` 恒为 1024、
         *   循环永不前进（实测 100% CPU 无输出）。必须再降一档。
         */
        p >>= 1;
    }
    if (p < FILE_CHAIN_MIN_WANT) {
        p = FILE_CHAIN_MIN_WANT;
    }
    return p;
}

/*
 * ★ T12 删除：原 `file_chain_walkable()`（"链能否只按结构走完"）已随 v2 块头去 next 一并删除。
 *   它的唯一用途是给失败路径猜"能不能顺着指针回收新链"；而 **v2 没有 next** ⇒ 新写的块链
 *   **根本走不通**（走也会在第一块就停）⇒ 那条启发式在 v2 上只会退化成"只释放首簇"（泄漏）✗。
 *   替代者就是**申请时记下的段表** `file_chain_seg_t`：它是位置本身（不是推导出来的），
 *   对两种布局都成立、且不依赖块头是否已写全 ✓ ⇒ 失败路径一律按段释放（`file_chain_release_segs`）。
 */

/** 按**已记的段**释放（分配阶段的失败路径：链头可能还没写全，不能顺着指针走）。 */
static void file_chain_release_segs(stfs_meta_context_t *ctx, const file_chain_seg_t *segs,
                                    uint32_t nseg)
{
    uint32_t i;

    for (i = 0u; i < nseg; i++) {
        if (segs[i].count != 0u && file_cluster_ok(ctx, segs[i].first) != 0u) {
            (void)stfs_meta_object_free(ctx, segs[i].first, segs[i].count);
        }
    }
}

/**
 * 申请 `nblocks` 个**连续优先**的增量簇，并把落点记成段表（`file_chain_seg_t`）。
 *
 * 为什么把这段从 `file_chain_write` 里提出来：R1b 纯追加快路也要"只申请**增量**簇、且与
 * 链式写**同策略**"。若在快路里再抄一遍退化循环，就等于把"物理连续性优先"这条纪律
 * 实现两遍 —— 本项目明令禁止"第二套实现"（两处一旦漂移，段数与盘上形态就再没有单一判据）。
 *
 * 退化的**不变量**（这里曾写出一个死循环，教训记在此处）：
 *   `level` 是"当前请求量"，**失败就下降、成功就保持**，两者都是严格单调的；
 *   `ask = min(level, remain)` 随 `got_blocks` 增长而单调递减 ⇒ 循环必然终止。
 * 反例（曾经的实现）：失败后退到 1024、成功后把 `want` 重置为**原值 1546** ⇒
 *   1546 再失败、再只退一级到 1024 ⇒ **同一对请求无限重复**（实测 100% CPU 不前进）。
 * 修法：成功后**不**重置 `level`（它已经是可满足的量）；只有新一段要不到时才再下降。
 *
 * 成功：`segs[0..*out_nseg)` 是段表、`*out_got == nblocks`；
 * 失败：**本函数负责**把自己申请过的簇全部归还（调用方零回收负担），返回 `rc`。
 */
static stfs_status_t file_alloc_blocks(stfs_meta_context_t *ctx, uint32_t nblocks,
                                       file_chain_seg_t *segs, uint32_t seg_cap,
                                       uint32_t *out_nseg, uint32_t *out_got)
{
    uint32_t nseg = 0u;
    uint32_t got_blocks = 0u;
    uint32_t level = nblocks;
    uint32_t degrade_steps = 0u;

    *out_nseg = 0u;
    *out_got = 0u;
    if (nblocks == 0u) {
        return STFS_OK;
    }
    while (got_blocks < nblocks) {
        uint32_t remain = nblocks - got_blocks;
        uint32_t ask = (level < remain) ? level : remain;
        stfs_cluster_t c = 0u;
        stfs_status_t rc;

        if (ask == 0u) {
            break;
        }
        rc = stfs_meta_alloc_clusters(ctx, ask, (uint32_t)STFS_ST_PURPOSE_NORMAL, &c);
#ifdef STFS_META_TRACE_CORRUPT
        /*
         * [ALLOC] 一行定生死（维护者 2026-11-13 批的取证）：
         *   看 round/ask/rc/got/nseg/level ——
         *     · ask 已降到 32 仍 NO_SPACE ⇒ 30/70 侧拒绝（不是 40 的申请量问题）；
         *     · ask 一直很大 ⇒ 下降没触发（level 初值/退化步数有界太早）；
         *     · 成功但 nseg 涨得很快 ⇒ 多段累加在按预期工作。
         */
        {
            static unsigned g_alloc_round;

            g_alloc_round += 1u;
            (void)fprintf(stderr, "[ALLOC] round=%u ask=%u rc=%d got=%u nseg=%u level=%u\n",
                          g_alloc_round, (unsigned)ask, (int)rc, (unsigned)got_blocks,
                          (unsigned)nseg, (unsigned)level);
        }
#endif
        if (rc != STFS_OK) {
            if (rc != STFS_ERR_NO_SPACE) {
                file_chain_release_segs(ctx, segs, nseg);
                return rc;                    /* 非"空间不足" ⇒ 如实上浮，不退让 */
            }
            if (level <= FILE_CHAIN_MIN_WANT) {
                break;                        /* 已到下限仍拿不到 ⇒ 卷真的没有可用大段 */
            }
            {
                uint32_t nxt = file_chain_next_want(level);

                if (nxt >= level) {
                    nxt = level / 2u;         /* ★ 兜底：本循环**必须**严格下降 */
                }
                if (nxt < FILE_CHAIN_MIN_WANT) {
                    nxt = FILE_CHAIN_MIN_WANT;
                }
                level = nxt;
            }
            degrade_steps += 1u;
            if (degrade_steps > FILE_CHAIN_DEGRADE_MAX_STEPS) {
                break;                        /* ★ 有界：不允许无限试探 */
            }
            continue;
        }
        if (nseg >= seg_cap) {
            /* 记账放不下 ⇒ 归还本段并如实失败（绝不"漏记一段"→ 泄漏） */
            (void)stfs_meta_object_free(ctx, c, ask);
            file_chain_release_segs(ctx, segs, nseg);
            return STFS_ERR_NO_SPACE;
        }
        segs[nseg].first = c;
        segs[nseg].count = ask;
        nseg += 1u;
        got_blocks += ask;
        /*
         * **不在这里写临时块头**（曾经写过，已删）：它唯一的用处是让"失败路径能顺着链走"，
         * 但本函数的失败路径用的是 `file_chain_release_segs`（按**已记的段**释放，不解析链），
         * 而 T12 之后 v2 块头**没有 next**、链根本走不通 ⇒ "顺链回收"这条路彻底不存在了。
         * 而按"申请量"预写块头在退化时会白写：探测 1024 簇失败前先把 1024 个块头写一遍 ——
         * 6 MiB 用例实测把这步放大成分钟级，收益为零。块头统一由调用方写一次即可。
         */
        /* `level` **保持不变**：这个请求量刚刚被证明可满足 ⇒ 继续按它要。 */
    }
    if (got_blocks < nblocks) {
        file_chain_release_segs(ctx, segs, nseg);
        return STFS_ERR_NO_SPACE;
    }
    *out_nseg = nseg;
    *out_got = got_blocks;
    return STFS_OK;
}

/*
 * ★ T12 删除：原 `file_chain_release_smart()`（"先试顺链走，不成立才按段释放"）同样随 v2 去 next
 *   删除 —— v2 新链**不可能**顺链走完 ⇒ 那个"先试"必然失败，只会多读一个块头再退回按段释放。
 *   现在失败路径直接调 `file_chain_release_segs()`（申请时的段表就是位置的权威记录 ✓）。
 */

/**
 * 写一整条独立簇块链（**物理连续性优先**），数据取自"旧内容 + 可选覆盖写"。
 *
 * ★ T12：本函数写出的块头**一律是 v2 布局**（`[used][flags][crc][reserved]`，**没有 next**）——
 *   因为调用方（`file_data_relayout`）随后**必须**把映射块写出来并把文件头标成 v2；
 *   "映射分配失败就退回 v1 语义"那条老路已删除（见 `file_data_relayout` 里的理由）。
 *   ⇒ 段表不只是"给映射用的副产物"，它还是**唯一的块序描述**（v2 没有链可走）。
 *   ⇒ ★ B1（段表链化）：段数超过 `STFS_META_MAP_MAX_RUNS`(128) **不再是墙** —— 映射由
 *     `file_map_chain_emit` 按 128 段切片串链（>128 段照样描述得出来）；本函数只保证
 *     `nseg ≤ FILE_CHAIN_MAX_SEGS`（它交回的 `out_segs` 缓冲就是按这个上界给的）。
 *
 * 返回 `STFS_OK` 时 `*out_first`/`*out_count` 是链入口与块数；失败时**本函数负责**把
 * 自己申请过的簇全部归还（调用方零回收负担）。
 */
typedef struct file_chain_write_work {
    file_chain_seg_t segs[FILE_CHAIN_MAX_SEGS];
} file_chain_write_work_t;

static stfs_status_t file_chain_write_impl(stfs_meta_context_t *ctx, uint64_t new_size,
                                      uint64_t write_off, const uint8_t *write_base,
                                      uint64_t write_len, uint64_t old_size, file_reader_t *rd,
                                      stfs_cluster_t *out_first, uint32_t *out_count,
                                      file_chain_seg_t *out_segs, uint32_t *out_nseg, file_chain_write_work_t *ws);

/* 段表归并：输入按 `first` 升序的位置段（first/count 同下标），**原地**压紧并合并
 * 物理紧邻段，返回合并后段数。就地安全：写下标 w ≤ 读下标 i。
 * 单遍实现——旧实现拿 `mi-1` 比较，A+B 合并后第三段 C 再紧邻 B 时会比对已被清零的槽
 * ⇒ 漏合并 ⇒ 输出仍相邻 ⇒ 位图/链交叉校验误判 CORRUPT。 */
uint32_t stfs_meta_map_merge_adjacent(stfs_cluster_t *first, uint32_t *count, uint32_t nseg)
{
    uint32_t i;
    uint32_t w = 0u;

    if (first == NULL || count == NULL) {
        return 0u;
    }
    for (i = 0u; i < nseg; i++) {
        if (w > 0u && first[w - 1u] + count[w - 1u] == first[i]) {
            count[w - 1u] += count[i];      /* 紧邻 ⇒ 并入上一段（位置为权威） */
        } else {
            first[w] = first[i];
            count[w] = count[i];
            w++;
        }
    }
    return w;
}
static stfs_status_t file_chain_write(stfs_meta_context_t *ctx, uint64_t new_size,
                                      uint64_t write_off, const uint8_t *write_base,
                                      uint64_t write_len, uint64_t old_size, file_reader_t *rd,
                                      stfs_cluster_t *out_first, uint32_t *out_count,
                                      file_chain_seg_t *out_segs, uint32_t *out_nseg)
{
    stfs_meta_context_t *work_ctx;
    file_chain_write_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = ctx;
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_chain_write_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_chain_write_impl(ctx, new_size, write_off, write_base, write_len, old_size, rd, out_first, out_count, out_segs, out_nseg, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_chain_write_impl(stfs_meta_context_t *ctx, uint64_t new_size,
                                      uint64_t write_off, const uint8_t *write_base,
                                      uint64_t write_len, uint64_t old_size, file_reader_t *rd,
                                      stfs_cluster_t *out_first, uint32_t *out_count,
                                      file_chain_seg_t *out_segs, uint32_t *out_nseg, file_chain_write_work_t *ws)
{

    uint32_t cap = file_block_cap(ctx);
    uint64_t blocks64;
    uint32_t nblocks;
    uint32_t nseg = 0u;
    uint32_t got_blocks = 0u;
    stfs_cluster_t first = 0u;
    uint8_t  bhdr[STFS_META_FILE_BLOCKHEAD_BYTES];
    stfs_status_t rc;

    if (cap == 0u) {
        return STFS_ERR_NOT_SUPPORTED;   /* 簇装不下块头 ⇒ 本布局不成立（不硬编造） */
    }
    /*
     * 块数是**计数域**（u32）：文件头 `block_count` 本就是 u32 ⇒ 单文件数据块数上限
     *   UINT32_MAX（4 KiB 簇下约 16 TiB）。换算用"商 + 余非零"，避免
     *   `new_size + cap - 1` 的 u64 回绕；越界 ⇒ **如实拒**（NO_SPACE，不截断、不绕回）。
     */
    blocks64 = new_size / (uint64_t)cap + ((new_size % (uint64_t)cap) != 0u ? 1u : 0u);
    if (blocks64 > (uint64_t)UINT32_MAX) {
        return STFS_ERR_NO_SPACE;
    }
    nblocks = (uint32_t)blocks64;

    /* ---- ① 整块连续申请优先：一次要够 `nblocks` 簇 ------------------------- */
    /*
     * 申请与退化策略是**唯一实现**（`file_alloc_blocks`）：R1b 纯追加快路申请**增量**簇时
     * 走的是同一段代码 ⇒ "连续优先 / 几何退化 / 有界试探"三条纪律不会在两处漂移 ✓。
     * 失败时该函数已把申请过的簇全部归还，故这里直接上浮。
     */
    rc = file_alloc_blocks(ctx, nblocks, ws->segs, FILE_CHAIN_MAX_SEGS, &nseg, &got_blocks);
    if (rc != STFS_OK) {
        return rc;
    }
    if (got_blocks != nblocks) {
        /* 记账与请求量不一致（`file_alloc_blocks` 的契约是"成功即全拿到"）⇒ 不猜，回收后失败 */
        file_chain_release_segs(ctx, ws->segs, nseg);
        return STFS_ERR_NO_SPACE;
    }
    first = (nseg != 0u) ? ws->segs[0].first : 0u;

    /* ---- ② 逐块写最终块头 + 数据（段内块号 = 首簇 + 段内下标，**连续**） ---- */
    {
        uint32_t k = 0u;                          /* 全局块号 */
        uint32_t si;

        for (si = 0u; si < nseg; si++) {
            uint32_t j;

            for (j = 0u; j < ws->segs[si].count; ) {
                stfs_cluster_t cur = ws->segs[si].first + j;
                uint64_t remain = new_size - (uint64_t)k * (uint64_t)cap;
                uint32_t used = (uint32_t)((remain > (uint64_t)cap) ? (uint64_t)cap : remain);

                /*
                 * ★ T12：v2 布局 —— **不再计算也不写入 next** ✓（"下一块在哪"只由映射回答）。
                 *   末块标记照旧写（它是 `flags` 位，v2 读路径不当判据用，但保留给诊断/维护者读盘 ✓）。
                 */
                file_blockhead_put(bhdr, FILE_BH_V2, 0u, used,
                                   (k + 1u == nblocks)
                                       ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST
                                       : 0u);
                /*
                 * ★ 整簇一次写（任务书 §6）：当本块的**数据区**被调用方缓冲区**完整覆盖**时，
                 *   把 [块头][数据] 组合成一次写 ✓ ⇒ 每块 **1 次介质 IO**（原先是"块头 + 载荷"两次，
                 *   且载荷那次因簇已被写实而走读-改-写 ⇒ 合计约 3 次 ✗）。
                 *   未覆盖（含空洞/旧内容/跨源）⇒ 仍走"块头 + 三分填充"的通用路径 ✓（语义不变）。
                 */
                /* ★批写：同段连续、整块完整覆盖 ⇒ 8 簇/32KiB 一次设备写（与 100ms 超时相容）。
                 *   30 负责簇头/CRC（唯一实现）；取不到 staging 或区间异常 ⇒ 退回逐块。 */
                {
                    uint64_t boff = (uint64_t)k * (uint64_t)cap;
                    uint64_t wend = write_off + write_len;
                    /* 容量按**簇字节数**算（2026-11-13 修正）：30 的契约是 staging_len >= n * cluster_bytes，
                     * 而 cluster_bytes = payload_bytes + 8（簇头）；用 payload_bytes 当除数会高估 n，
                     * 导致 30 返回 BUFFER_TOO_SMALL、白跑一次组装后回退（不写坏，但白费）。 */
                    uint32_t clu_bytes = ctx->payload_bytes + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
                    uint32_t maxb = (ctx->io_scratch != NULL && ctx->payload_bytes != 0u)
                                        ? (uint32_t)(ctx->io_scratch_bytes / clu_bytes) : 0u;

                    /* 批大小 = min(staging, 调用方按**实测速率**给的预算)；0 = 保守 8 簇。 */
                    {
                        uint32_t by_budget = (ctx->io_batch_bytes != 0u && ctx->payload_bytes != 0u)
                                                 ? (ctx->io_batch_bytes / ctx->payload_bytes) : 8u;
                        if (by_budget < 1u) { by_budget = 1u; }
                        if (by_budget < maxb) { maxb = by_budget; }
                    }
                    if (maxb > FILE_IO_BATCH_MAX) { maxb = FILE_IO_BATCH_MAX; }
                    if (used == cap && maxb >= 2u && boff >= write_off && boff + (uint64_t)used <= wend) {
                        uint32_t chunk = ws->segs[si].count - j;
                        uint32_t t;
                        uint8_t heads[FILE_IO_BATCH_MAX * STFS_META_FILE_BLOCKHEAD_BYTES];
                        stfs_st_io_result_t bres;

                        if (chunk > maxb) { chunk = maxb; }
                        for (t = 0u; t < chunk; t++) {
                            uint64_t b2 = ((uint64_t)k + (uint64_t)t) * (uint64_t)cap;
                            uint64_t rem2 = new_size - b2;
                            uint32_t u2 = (rem2 > (uint64_t)cap) ? cap : (uint32_t)rem2;
                            if (u2 != cap || b2 < write_off || b2 + (uint64_t)u2 > wend) { chunk = t; break; }
                            file_blockhead_put(heads + (size_t)t * STFS_META_FILE_BLOCKHEAD_BYTES,
                                               FILE_BH_V2, 0u, cap,
                                               ((k + t + 1u) == nblocks)
                                                   ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                        }
                        memset(&bres, 0, sizeof(bres));
                        bres.struct_size = (uint32_t)sizeof(bres);
                        if (chunk >= 2u &&
                            stfs_st_write_clusters_headed(ctx->storage_handle, cur, chunk,
                                                          heads,
                                                          (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                          write_base + (size_t)(boff - write_off),
                                                          cap, ctx->io_scratch,
                                                          ctx->io_scratch_bytes,
                                                          (uint32_t)STFS_ST_PURPOSE_NORMAL, &bres) == STFS_OK) {
                            j += chunk;
                            k += chunk;
                            continue;
                        }
                    }
                }
                {
                    uint64_t boff = (uint64_t)k * (uint64_t)cap;
                    uint64_t wend = write_off + write_len;

                    if (used != 0u && boff >= write_off && boff + (uint64_t)used <= wend) {
                        stfs_st_io_result_t coco;

                        memset(&coco, 0, sizeof(coco));
                        coco.struct_size = (uint32_t)sizeof(coco);
                        rc = stfs_st_cluster_write_headed(
                            ctx->storage_handle, (stfs_cluster_t)cur,
                            bhdr, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                            write_base + (size_t)(boff - write_off), used,
                            (uint32_t)STFS_ST_PURPOSE_NORMAL, &coco);
                    } else {
                        /* 块头与数据区**同一笔写**：改前是「先写头、再分段写数据」，现由
                         * file_block_fill 内部一次写出 [0, HEAD+used)（2026-11-13，设计裁定）。 */
                        rc = file_block_fill(ctx, cur, (uint64_t)k * (uint64_t)cap, used,
                                             write_off, write_base, write_len, old_size, bhdr, rd);
                    }
                }
                if (rc != STFS_OK) {
                    file_chain_release_segs(ctx, ws->segs, nseg);
                    return rc;
                }
                j += 1u;
                k += 1u;
            }
        }
    }
    /*
     * ★ B1（段表链化）：写侧按 128 段切片串链（`file_map_chain_emit`，⌈n/128⌉ 片、每片 ≤128 段），
     *   故容量上 N > 128 已可表达。
     *   **2026-10-11 读侧链化落地 ⇒ 解除 2026-10-10 的安全兜底** ✓：读侧内容读
     *   （`file_reader_init`）、`seek`、`extents`、读预检、`append_fast` 已全部改用链感知装载器
     *   `file_map_load_all`（它把 `block_count` 当遍历上界 ⇒ 沿整链装载并过判据 C/D/E/F）⇒
     *   >128 段的文件**写得出也读得回** ✓。故本判据放开到 `FILE_CHAIN_MAX_SEGS`。
     *   仍留**缓冲面防御**：`out_segs` 按 `FILE_CHAIN_MAX_SEGS` 给，超出即说明
     *   `file_alloc_blocks` 违约 ⇒ 宁可自身回收 + 如实失败，也绝不越界写。
     */
    if (nseg > (uint32_t)FILE_CHAIN_MAX_SEGS) {
        file_chain_release_segs(ctx, ws->segs, nseg);
        return STFS_ERR_NO_SPACE;
    }
    *out_first = first;
    *out_count = nblocks;
    /* R1 v2：把段表交给调用方 —— 它就是"位置映射" ✓ */
    if (out_segs != NULL && out_nseg != NULL) {
        uint32_t si;
        *out_nseg = nseg;
        for (si = 0u; si < nseg; si++) {
            out_segs[si] = ws->segs[si];
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_file_open(stfs_handle_t volume,
                                  const stfs_file_open_options_t *opts,
                                  stfs_handle_t *out_handle, stfs_file_attrs_t *out_attrs,
                                  uint32_t *out_created)
{
    stfs_meta_context_t *ctx;
    stfs_subject_t psubj;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirent_t e;
    stfs_meta_handle_slot_t *slot;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint8_t  fbuf[STFS_META_FILEHEAD_BYTES];
    uint32_t got = 0u;
    uint32_t flen;
    const char *name = NULL;
    uint32_t nlen = 0u;
    uint32_t attrs_slots;
    stfs_status_t rc;

    if (opts == NULL || out_handle == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* --- v1 能力边界（如实声明，不发明）------------------------------------------- */
    if (opts->file_id != 0u) {
        return STFS_ERR_NOT_SUPPORTED;          /* 尚无 id 索引 */
    }
    /*
     * 注意：`STFS_FILE_FLAG_CREATE` 与 `STFS_FILE_FLAG_DIRECTORY` **共用 bit0**（两个枚举各定义一次）
     * ⇒ 在 `file_open` 里**不能**用该位判"要目录"（会把 CREATE 一起拒掉，本轮实测 -4 NOT_SUPPORTED）。
     * "要目录"的情形由下面"命中却非文件 ⇒ `STFS_ERR_IS_DIR`"覆盖。
     */
    if ((opts->flags & ((uint64_t)STFS_FILE_FLAG_TRUNCATE | (uint64_t)STFS_FILE_FLAG_NO_FOLLOW |
                        (uint64_t)STFS_FILE_FLAG_DELETE_ON_CLOSE |
                        (uint64_t)STFS_FILE_FLAG_BYPASS_CACHE)) != 0u) {
        return STFS_ERR_NOT_SUPPORTED;          /* 数据路径/缓存语义留后续批次 */
    }
    if (opts->component != NULL) {
        name = opts->component;
    } else if (opts->path != NULL) {
        uint32_t i;
        for (i = 0u; opts->path[i] != '\0'; i++) {
            if (opts->path[i] == '/' || opts->path[i] == '\\') {
                return STFS_ERR_NOT_SUPPORTED;  /* 多分量路径解析留后续批次 */
            }
        }
        name = opts->path;
    } else {
        return STFS_ERR_INVALID_ARG;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /*
     * ★ **只读挂载必须能读文件**（2026-09-29 修复；修复流 Finding A + 协调批准）：
     *   本函数同时服务 `open(已存在)` 这条**纯读**路径（只加载目录、查条目、分配句柄槽，**不落盘**）
     *   ⇒ 只有「要 CREATE」或「显式要写权限」时才过写闸门；否则只读卷上连 get/stat/extents 都做不了
     *   （实测 rc=-61 READ_ONLY）。
     */
    if (((opts->flags & (uint64_t)STFS_FILE_FLAG_CREATE) != 0u) ||
        ((opts->access & (uint64_t)STFS_ACCESS_WRITE) != 0u)) {
        rc = stfs_meta_write_allowed(ctx);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    rc = stfs_meta_check_name(name, STFS_META_MAX_NAME_BYTES);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->handle_slots == NULL || ctx->handle_capacity == 0u) {
        return STFS_ERR_NO_SPACE;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_INIT_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    rc = stfs_meta_dir_parent_subject(volume, opts->dir, &psubj);
    if (rc != STFS_OK) {
        return rc;
    }
    while (nlen < STFS_META_MAX_NAME_BYTES && name[nlen] != '\0') {
        nlen++;
    }
    if (nlen == 0u) {
        return STFS_ERR_NAME_INVALID;
    }
    buf = ctx->obj_scratch;
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;                /* 目录块载荷需要整块容量 */
    }
    /* 全链查重（条目可能在链上任意一块）：只查末块会把"已存在"漏掉。 */
    {
        stfs_subject_t hit_subj;
        uint32_t hit_chunk = 0u;
        /* ★一次走链（2026-11-11 性能批）：旧版查重后再 load 同一块一遍 ⇒ 合并入口带回块头。 */
        stfs_meta_dir_head_t hdh;
        uint32_t hgot = 0u;
        stfs_meta_dirview_t hdv;
        stfs_status_t hrc = stfs_meta_dir_find_entry_loaded(volume, &psubj, name, &e, &hit_chunk,
                                                           buf, &hdh, &hit_subj, &hgot);
        if (hrc == STFS_OK) {
            /* 命中在 hit_chunk：buf 已是那一块，hdh/hgot/hit_subj 由上一步带回。 */
            stfs_status_t lrc = stfs_meta_dirview_init(&hdv, stfs_meta_dirhead_entries(buf),
                                                      hdh.entry_bytes, hdh.entry_cap);
            if (lrc != STFS_OK) {
                return lrc;
            }
            dh = hdh;
            dv = hdv;
            got = hgot;
            rc = STFS_OK;
        } else {
            rc = hrc;
        }
    }
    if (rc == STFS_OK) {
        /* 已存在 */
        if ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) {
            return STFS_ERR_IS_DIR;
        }
        if ((opts->flags & (uint64_t)STFS_FILE_FLAG_EXCLUSIVE) != 0u &&
            (opts->flags & (uint64_t)STFS_FILE_FLAG_CREATE) != 0u) {
            return STFS_ERR_ALREADY_EXISTS;
        }
        slot = stfs_meta_slot_alloc(volume, STFS_META_SLOT_FILE, &e.subject, e.object_cluster);
        if (slot == NULL) {
            return STFS_ERR_NO_SPACE;
        }
        slot->parent = psubj;
        slot->attrs_slot = e.attrs_slot;
        slot->has_parent = 1u;
        if (out_attrs != NULL) {
            stfs_file_attrs_t at;
            at.struct_size = STFS_META_ATTR_REC_BYTES;
            attrs_slots = dh.attrs_cap / STFS_META_ATTR_REC_BYTES;
            if ((uint32_t)e.attrs_slot < attrs_slots &&
                stfs_meta_attrs_area_get(buf + dh.attrs_off, dh.attrs_cap, e.attrs_slot, &at)
                    == STFS_OK) {
                *out_attrs = at;
            } else {
                memset(out_attrs, 0, sizeof(*out_attrs));
                out_attrs->struct_size = STFS_META_ATTR_REC_BYTES;
                out_attrs->subject = e.subject;
            }
        }
        *out_handle = (stfs_handle_t)(uintptr_t)slot;
        if (out_created != NULL) {
            *out_created = 0u;
        }
        return STFS_OK;
    }
    if (rc != STFS_ERR_NOT_FOUND) {
        return rc;                              /* CORRUPT 等照原样上报 */
    }
    if ((opts->flags & (uint64_t)STFS_FILE_FLAG_CREATE) == 0u) {
        return STFS_ERR_NOT_FOUND;
    }
    /* --- 创建空文件（父目录条目 + 文件对象，同一事务）----------------------------- */
    {
        stfs_meta_dirent_t ne;
        uint32_t slot_idx = 0u;
        uint32_t fid;
        uint8_t *attrs;
        stfs_file_attrs_t at;
        stfs_subject_t chunk_subj;

        /* 保证末块还能放一条（满则按需扩一块；扩容规则只在 dir.c::ensure_room 一处），
         * 然后**重新读末块**：扩过块之后末块换了，而且必须拿到**这一块自己的主体**
         * （块 i>0 的主体 ≠ 目录自身主体；拿错了会把块 0 的内容顶掉）。 */
        rc = stfs_meta_dir_ensure_room(volume, &psubj, name);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = stfs_meta_dir_load_ex(volume, &psubj, buf, &dv, &dh, &got, &chunk_subj);
        if (rc != STFS_OK) {
            return rc;
        }
        attrs = buf + dh.attrs_off;

        memset(&ne, 0, sizeof(ne));
        ne.name_len = (uint16_t)nlen;
        ne.flags = 0u;                          /* 非目录 */
        ne.subject.kind = (uint32_t)STFS_SUBJECT_FILE;
        /* v3 身份：subject.a = **持久唯一对象 ID**（单调分配、不复用），name_hash 只做查找筛选。 */
        {
            uint64_t oid = 0u;

            rc = stfs_meta_obj_id_alloc(ctx, &oid);
            if (rc != STFS_OK) {
                return rc;
            }
            fid = oid;
        }
        ne.subject.a = fid;
        ne.subject.b = 0u;
        ne.name_hash = stfs_meta_name_hash(name);
        ne.name = name;
        rc = stfs_meta_attrs_area_alloc(attrs, dh.attrs_cap, &slot_idx);
        if (rc != STFS_OK) {
            return rc;
        }
        memset(&at, 0, sizeof(at));
        at.struct_size = STFS_META_ATTR_REC_BYTES;
        at.class_ = 0u;                          /* 文件 */
        at.subject = ne.subject;
        at.file_id = (uint64_t)fid;              /* file_id = 自身 subject.a */
        at.folder_id = psubj.a;                  /* folder_id = 父目录的 FolderId */
        at.link_count = 1u;
        at.created_ns = (int64_t)stfs_meta_now_ns(ctx);
        at.modified_ns = at.created_ns;
        at.accessed_ns = at.created_ns;
        /* Windows ordinary files start with ARCHIVE; preserve that default
         * in ntfs_attrs so Shell copy/stat observes equal source/destination bits. */
        at.ntfs_attrs = 0x20u;
        rc = stfs_meta_attrs_area_put(attrs, dh.attrs_cap, slot_idx, &at);
        if (rc != STFS_OK) {
            return rc;
        }
        ne.attrs_slot = slot_idx;
        rc = stfs_meta_dirview_insert(&dv, &ne);
        if (rc != STFS_OK) {
            return rc;
        }
        stfs_meta_dirhead_set_entry_bytes(buf, dv.used);
        slot = stfs_meta_slot_alloc(volume, STFS_META_SLOT_FILE, &ne.subject, 0u);
        if (slot == NULL) {
            return STFS_ERR_NO_SPACE;
        }
        slot->parent = psubj;
        slot->attrs_slot = ne.attrs_slot;
        slot->has_parent = 1u;
        flen = stfs_meta_filehead_init(fbuf, (uint32_t)sizeof(fbuf));
        if (flen == 0u) {
            stfs_meta_slot_free(slot);
            return STFS_ERR_NO_SPACE;
        }
        rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_stage_write(volume, &chunk_subj,
                                           (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                           (uint64_t)chunk_subj.a, 0u, 0u, buf, got);
        }
        if (rc == STFS_OK) {
            /*
             * ★ R9：把「父目录 FolderId + 属性槽号」随对象描述带下去（`owner_a/owner_b`），
             *   cow.c 会在**建主体表行的同一处**把它们写进 `parent_folder_id/attrs_slot`。
             *   为什么用这两个参数而不是新加 API：它们本来就在 `stage_write` 签名里，且对
             *   FILE 对象是空闲的（全仓只有主体表 root/shard 用它们）。
             *   注意 `psubj.a` 可能就是 **0**（根目录）—— 0 是**合法值**，不是"未知"（R9）。
             */
            rc = stfs_meta_txn_stage_write(volume, &ne.subject, (uint32_t)STFS_META_OBJ_FILE,
                                           (uint64_t)ne.subject.a, (uint32_t)psubj.a,
                                           (uint32_t)ne.attrs_slot, fbuf, flen);
        }
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
        }
        if (rc != STFS_OK) {
            (void)stfs_meta_txn_abort(volume, txn);
            stfs_meta_slot_free(slot);
            return rc;
        }
        if (out_attrs != NULL) {
            *out_attrs = at;
        }
        *out_handle = (stfs_handle_t)(uintptr_t)slot;
        if (out_created != NULL) {
            *out_created = 1u;
        }
        return STFS_OK;
    }
}


/* ==========================================================================
 * ★ B 类 #extent_query（维护者 2026-11-12 批准）：文件偏移 → 段的**唯一**观察面
 * ==========================================================================
 * 为什么落在 40：段表在它手上，Q1/Q2 那套洞编码也是它的盘上格式。让 05 解释
 *   「洞怎么表示」= 把盘上格式语义搬到装配层（分层倒退）⇒ 40 实现，05 一行别名。
 *
 * 分页轴是**字节偏移**（不是 `stream_enum` 那种下标）：`next_offset` = 本页最后一段的
 *   `file_offset + byte_length`（= 第一个**没返回**的段的起点）；0 = 已走完。
 *   游标只由本层解释（它不是不透明令牌，但消费方**只能**原样回传，不得自行推算）。
 *
 * 与契约的三处对照（都不猜）：
 *   · `max_entries == 0` / `entries == NULL` / `flags != 0` ⇒ `INVALID_ARG`（不猜）；
 *   · 段表链 > 256 段 ⇒ 如实 `BUFFER_TOO_SMALL`，且 `entry_count = 0`、`next_offset = start_offset`
 *     （**不假装走完**，也不给半份）；
 *   · `start_offset > 文件大小` ⇒ 0 项 + `next_offset = 0`。
 *
 * 洞（C3）：`first == STFS_CLUSTER_NONE` 的段按 `STFS_EXTENT_HOLE` 发射（`cluster_count = 0`、
 *   `first_cluster = 0`）。**稀疏洞的盘上形态尚未实现**（债务 D-5）⇒ 今天段表里不会出现洞，
 *   本函数的洞分支等稀疏落地后自动生效，不需要再改这里。
 *
 * 末段截断（诚实性）：段表是按**簇**分配的，末段的 `byte_length` 截到文件大小为止
 *   （`file_offset + byte_length == size_bytes`），因此末段可能出现
 *   `byte_length < cluster_count × cluster_size`；其余段恒等。
 */
stfs_status_t stfs_meta_file_extent_query(stfs_handle_t volume,
                                          const stfs_extent_query_options_t *opts,
                                          stfs_extent_query_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_meta_handle_slot_t *slot;
    stfs_meta_file_head_t fh;
    stfs_file_attrs_t attrs;
    uint8_t hbuf[STFS_META_FILEHEAD_BYTES];
    /* ★ P1（维护者 2026-11-12）：段表**不占栈** —— 256×8 + 256×4 = 3072 B 会超内核栈帧上限
     *   （drv-win 实测 `stack frame size (3512) exceeds limit (2048)`）。改走 40 的工作区：
     *   两段紧邻（`first` 8 字节对齐在前，`len` 在后），mark/reset 模式同 `dir.c` 的
     *   `dir_recycle_purge_one`。工作区不够 ⇒ 如实 `NO_SPACE`，**绝不**退回栈上大数组。 */
    stfs_cluster_t *first;
    uint32_t *len;
    uint8_t *ws;
    uint32_t mark;
    stfs_file_extent_t *ents;
    uint32_t got = 0u;
    uint32_t n = 0u;
    uint32_t i;
    uint32_t emitted = 0u;
    uint64_t off = 0u;
    uint64_t size = 0u;
    uint64_t cs;
    stfs_gen_t gen = 0u;
    stfs_status_t rc;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size != 0u && opts->struct_size < (uint32_t)sizeof(*opts)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->flags != 0u) {
        return STFS_ERR_INVALID_ARG;          /* 保留位必须 0：不认识的东西不猜 */
    }
    if (opts->entries == NULL || opts->max_entries == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    slot = stfs_meta_slot_of(opts->file, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    memset(&attrs, 0, sizeof(attrs));
    attrs.struct_size = (uint32_t)sizeof(attrs);
    rc = stfs_meta_file_get_attr(volume, opts->file, 0u, &attrs);
    if (rc != STFS_OK) {
        return rc;
    }
    size = attrs.size_bytes;
    cs = (uint64_t)ctx->ledger.cluster_size;   /* 盘上权威：总账的簇大小 */
    if (cs == 0u) {
        STFS_RET_CORRUPT();              /* 簇大小未知：不猜 */
    }
    if (size == 0u) {
        return STFS_OK;                       /* 空文件：0 段，next_offset = 0 */
    }
    if (opts->start_offset > size) {
        return STFS_OK;                       /* 越过文件尾：0 项 + next_offset = 0 */
    }
    rc = stfs_meta_subject_read(volume, &slot->subject, hbuf, (uint32_t)sizeof(hbuf), &got, &gen);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_filehead_validate(hbuf, got, &fh);
    if (rc != STFS_OK) {
        return rc;
    }
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_NONE) {
        /* 载荷内单块：没有簇级位置可报 ⇒ 如实说不支持，**不**编一个假段。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK) {
        /* pack 成员：数据在共享容器里，成员在容器内的偏移本层没有权威 ⇒ 如实不支持。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (fh.map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK) {
        STFS_RET_CORRUPT();
    }
    mark = ctx->work_used;
    ws = (uint8_t *)stfs_meta_work_acquire(
        ctx, (uint32_t)(STFS_META_FILE_MAP_MAX_CHAIN_RUNS *
                        (sizeof(stfs_cluster_t) + sizeof(uint32_t))));
    if (ws == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    first = (stfs_cluster_t *)(void *)ws;
    len = (uint32_t *)(void *)(ws + (STFS_META_FILE_MAP_MAX_CHAIN_RUNS * sizeof(stfs_cluster_t)));
    rc = stfs_meta_file_map_load_cap(volume, fh.map_blk, (uint64_t)fh.block_count, first, len,
                                     (uint32_t)STFS_META_FILE_MAP_MAX_CHAIN_RUNS, &n);
    if (rc == STFS_ERR_BUFFER_TOO_SMALL) {
        /* 装不下整条链 ⇒ 如实报错、**不**给半份（少报的段会被当空闲）。 */
        out->entry_count = 0u;
        out->next_offset = opts->start_offset;
        ctx->work_used = mark;
        return rc;
    }
    if (rc != STFS_OK) {
        ctx->work_used = mark;
        return rc;
    }
    ents = (stfs_file_extent_t *)opts->entries;
    for (i = 0u; i < n; i++) {
        uint64_t run_off = off;
        uint64_t run_bytes = (uint64_t)len[i] * cs;

        off += run_bytes;
        if (run_off + run_bytes <= opts->start_offset) {
            continue;                         /* 整段在起点之前 */
        }
        if (emitted >= opts->max_entries) {
            break;                            /* 页满：**不切段**，游标停在段边界 */
        }
        if (run_off >= size) {
            break;                        /* 段起点已在文件尾之后：不属于本文件 */
        }
        memset(&ents[emitted], 0, sizeof(ents[emitted]));
        ents[emitted].struct_size = (uint32_t)sizeof(ents[emitted]);
        if (first[i] == STFS_CLUSTER_NONE) {
            ents[emitted].flags = (uint32_t)STFS_EXTENT_HOLE;
            ents[emitted].first_cluster = 0u;
            ents[emitted].cluster_count = 0u; /* 洞不占簇 */
        } else {
            ents[emitted].flags = (uint32_t)STFS_EXTENT_DATA;
            ents[emitted].first_cluster = first[i];
            ents[emitted].cluster_count = (uint64_t)len[i];
        }
        ents[emitted].file_offset = run_off;
        ents[emitted].byte_length = run_bytes;
        if (ents[emitted].file_offset + ents[emitted].byte_length > size) {
            /* 末段截到文件尾（段表是簇粒度，文件大小是字节粒度） */
            ents[emitted].byte_length = size - ents[emitted].file_offset;
        }
        emitted += 1u;
    }
    /* ★ 自报值必须等于**实际写入数**：不一致就是内部错，如实报错，绝不截断。 */
    out->entry_count = emitted;
    if (emitted == 0u) {
        out->next_offset = 0u;                /* 没有更多了 */
    } else {
        out->next_offset = ents[emitted - 1u].file_offset + ents[emitted - 1u].byte_length;
        if (out->next_offset >= size) {
            out->next_offset = 0u;            /* 已经到文件尾 ⇒ 走完 */
        }
    }
    ctx->work_used = mark;                    /* 所有出口都必须复位（漏一处 = 工作区泄漏） */
    return STFS_OK;
}

/* ==========================================================================
 * ★ R9（维护者 2026-11-13 裁定）：`file_query` 的 40 侧唯一入口
 * ==========================================================================
 * 为什么需要它：API 的 `file_query` 按 **file_id** 查属性，而 40 的 `file_get_attr` 按**句柄槽**查
 *   —— 查找键不同。属性记录与 `attrs_slot` 只在**父目录载荷**里，所以必须有「file_id → 目录项」
 *   的反向指针（R9 落的就是它）。**不许**用 `dir_enum` 全树扫：那是复刻解释权，也是 O(N) 假实现。
 *
 * 查法（三步，全部有界于**主体表行数**，不是目录树规模）：
 *   ① 扫主体表行找 `kind == FILE && a == file_id` ⇒ 取 `parent_folder_id` / `attrs_slot`；
 *   ② 由 `parent_folder_id` 找父目录主体（根目录 = `{FOLDER_LOG, 0, 0}`，**0 是合法值不是「未知」**）；
 *   ③ 读父目录载荷，找 `subject.a == file_id` 的条目 ⇒ 名字拷进调用方缓冲、属性按 `attrs_slot` 读。
 *
 * **门控顺序（R9 硬要求）**：`format_minor == LEGACY` ⇒ `NOT_SUPPORTED`，**先于一切查找**
 *   （不 memset attrs、不扫表）——「这个卷查不了」与「没有这个文件」是两码，**不许混**。
 *
 * 为什么带 `name_buf`：`stfs_meta_dirent_t::name` 是**借用指针**（meta.h 明写「指向调用方存储」），
 *   载荷缓冲返回后就会被下一次调用复用 ⇒ 名字必须拷进调用方缓冲，出参里指向它。
 *
 * **回收站里的对象（设计裁定 D，2026-11-13）：下面两件事同时成立，这是设计不是缺陷**
 *   ① 主体表行仍是 `ACTIVE`（对象**没被销毁**、可还原）—— 「对象还在」的证据在**行**上；
 *   ② 它的 dirent 是 `RECYCLE` ⇒ 按名字查不到，**按 id 也查不到**（本函数跳过 RECYCLE 条目）。
 *   为什么按 id 也返回 `NOT_FOUND`：本入口的唯一消费者是驱动把「活句柄 / 活 FileId」映射到
 *   父目录 + 属性，而回收站对象**不会有活句柄**；若返回墓碑条目，调用方极易把「回收站里的旧对象」
 *   当成「当前同名文件」—— 那正是 R9 要消灭的「看起来查到了」。
 *   ★ **不要**为了「查得到」去让本函数接受 `RECYCLE` 条目（那是把语义混回去）。
 */
stfs_status_t stfs_meta_file_query_by_id(stfs_handle_t volume, uint64_t file_id,
                                         stfs_subject_t *out_parent,
                                         stfs_meta_dirent_t *out_dirent,
                                         char *name_buf, uint32_t name_cap,
                                         stfs_file_attrs_t *out_attrs)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_dir_head_t dh;
    stfs_meta_dirview_t dv;
    stfs_meta_dirent_t e;
    stfs_subject_t fsubj;
    stfs_subject_t psubj;
    uint32_t pid = 0u;
    uint32_t aslot = 0u;
    uint32_t i;
    uint32_t got = 0u;
    uint32_t cursor = 0u;
    uint32_t off = 0u;
    uint32_t found = 0u;
    uint32_t nlen;
    uint32_t ci;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (file_id == 0u || out_dirent == NULL || out_attrs == NULL || name_buf == NULL ||
        name_cap == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* ① 门控：先于一切查找（旧卷 = 这个卷查不了，不是「没有这个文件」）
     *
     * REV:2026-12-02-3 **这一档已经整个退役**：`format_minor < REVERSE_PTR` 的卷现在在
     * `stfs_meta_volume_open` 里就**如实拒**（`NOT_SUPPORTED`，维护者当天裁定「V1 兼容允许撤」）
     * ⇒ 正常路径下挂不到句柄，本闸门**不可达**，保留它是防御性判据（例如有人绕过卷层直接
     * 拿老 ctx 调本入口）。
     * 这里**仍返回 NOT_SUPPORTED**：反向指针（`parent_folder_id` / `attrs_slot`）在旧卷上
     * 不存在，编一个"查到了"就是给调用方假 attrs —— 那是比"查不了"更坏的降级。
     * 一句话：**卷要能挂上（已做到），这一条查询要如实说"查不了"**。 */
    if (ctx->ledger.format_minor < (uint32_t)STFS_DISK_FORMAT_MINOR_REVERSE_PTR) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (ctx->obj_scratch == NULL || ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    /* ② 文件行（主体表扫描：行数是唯一上界，与目录树规模无关） */
    memset(&fsubj, 0, sizeof(fsubj));
    for (i = 0u; i < ctx->subject_table.head.count; i++) {
        const stfs_meta_subject_entry_t *row = &ctx->subject_table.entries[i];

        if (row->subject.kind != (uint32_t)STFS_SUBJECT_FILE || row->subject.a != file_id) {
            continue;
        }
        if (row->state == (uint32_t)STFS_SUBJECT_STATE_DEAD) {
            continue;
        }
        fsubj = row->subject;
        pid = row->parent_folder_id;      /* R9：0 = 根目录（合法值） */
        aslot = row->attrs_slot;          /* R9：0 = 0 号槽（合法值） */
        found = 1u;
        break;
    }
    if (found == 0u) {
        return STFS_ERR_NOT_FOUND;
    }
    /* ③ 父目录主体 */
    memset(&psubj, 0, sizeof(psubj));
    psubj.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    psubj.a = pid;
    psubj.b = 0u;
    if (pid != 0u) {
        uint32_t have = 0u;

        for (i = 0u; i < ctx->subject_table.head.count; i++) {
            const stfs_meta_subject_entry_t *row = &ctx->subject_table.entries[i];

            if (row->subject.kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG ||
                row->subject.a != pid || row->state == (uint32_t)STFS_SUBJECT_STATE_DEAD) {
                continue;
            }
            psubj = row->subject;         /* 带 b（盐）⇒ 才能定位对象 */
            have = 1u;
            break;
        }
        if (have == 0u) {
            return STFS_ERR_NOT_FOUND;    /* 父目录已不在 ⇒ 条目也无从谈起 */
        }
    }
    /*
     * ④ 在父目录里找这个 file_id 的条目 —— **必须遍历整条块链**。
     *   ★ 这一条是实测教训（2026-11-13）：第一版只 `subject_read` 了块 0，
     *   而目录一旦链化（条目放不下就扩块，见 `dir.c::ensure_room`），新条目落在**后面的块**里 ⇒
     *   查询对「刚建的文件」返回 NOT_FOUND，看起来像「创建没写条目」，其实是**本函数只读了第一块**。
     *   链长不设格式上限（旧的 `STFS_META_DIR_MAX_CHUNKS = 64` 已按 README 拆除）⇒
     *   走到 `dir_load_chunk` 报错为止（= 链尾），另加 4096 的硬上界防死循环。
     */
    found = 0u;
    for (ci = 0u; ci < 4096u && found == 0u; ci++) {
        stfs_subject_t csubj;

        rc = stfs_meta_dir_load_chunk(volume, &psubj, ci, ctx->obj_scratch, &dh, &csubj, &got);
        if (rc != STFS_OK) {
            break;                       /* 链走完（或块读不出）：到此为止，不猜 */
        }
        rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch),
                                    dh.entry_bytes, dh.entry_cap);
        if (rc != STFS_OK) {
            return rc;
        }
        cursor = 0u;
        while (stfs_meta_dirview_next_raw(&dv, &cursor, &e, &off) == STFS_OK) {
            if (e.name_len == 0u) {
                continue;
            }
            if ((e.flags & (STFS_META_DIRENT_FLAG_TOMB | STFS_META_DIRENT_FLAG_RECYCLE)) != 0u) {
                continue;
            }
            if (e.subject.kind == fsubj.kind && e.subject.a == fsubj.a) {
                found = 1u;
                break;
            }
        }
    }
    if (found == 0u) {
        return STFS_ERR_NOT_FOUND;
    }
    /* ⑤ 名字拷进调用方缓冲（`e.name` 借用的是载荷缓冲，返回后即失效） */
    nlen = (uint32_t)e.name_len;
    if (nlen >= name_cap) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(name_buf, e.name, (size_t)nlen);
    name_buf[nlen] = '\0';
    *out_dirent = e;
    out_dirent->name = name_buf;
    /* ⑥ 属性：按行里的 `attrs_slot`（R9 权威）从父目录属性区读 */
    rc = stfs_meta_attrs_area_get(ctx->obj_scratch + dh.attrs_off, dh.attrs_cap, aslot, out_attrs);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_parent != NULL) {
        *out_parent = psubj;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_file_close(stfs_handle_t handle)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);
    stfs_meta_context_t *ctx;
    stfs_status_t rc = STFS_OK;
    uint32_t absorbed = 0u;
    uint32_t di;

    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;         /* 目录句柄请走 dir 面（不在这里静默接受） */
    }
    /*
     * ★ B2（小文件合并）· 步骤 3c：**关闭时自动收纳**（设计裁定 Q5；零持久游标）。
     *
     * 触发点为什么选这里：写路径结束时"成员内容已提交"，而"卷内够格的成员 ≥ 2"只有**收纳扫描**
     *   回答得了；关闭是"这一批小文件写完了"的**唯一自然边界** ⇒ 不需要后台线程、不需要持久
     *   待收队列、不需要调用方另调一次 API（也就没有"忘了调用"这种漏）。
     *
     * 三处**刻意不做**（都是"不猜"，不是省事）：
     *   · `pack_scratch == NULL` ⇒ 不收纳：收纳是优化，不是正确性前提 ⇒ 既有调用方（含全部既有
     *     单测）行为**逐字不变**；
     *   · 只读挂载 / 事务进行中 ⇒ 不收纳：收纳内部要逐成员开事务，**绝不**在别人事务里嵌套事务，
     *     也**绝不**假装在只读卷上能写。
     *     ——「事务进行中」的判据是 state == STFS_META_TXN_BEGUN，**不是** state == IDLE：
     *     状态机里 COMMITTED(2) 表示「上一次事务已提交、当前无进行中事务」（txn.c 提交后把
     *     state 停在 COMMITTED），而普通写路径收尾时正是 COMMITTED ⇒ 只认 IDLE 会让
     *     「刚写完就关」这条**唯一自然触发路径**永远触发不了（3c 首轮实测：关闭后成员头仍
     *     停在 v1，收 0 个）。故接受 IDLE || COMMITTED（= != BEGUN）；UNCERTAIN 不放行，
     *     让不确定性留在恢复流程手里，不在关闭路径上被「顺手」救活；
     *   · 句柄没有父目录信息（`has_parent == 0`）⇒ 不收纳：不知道收哪个目录（不猜）。
     *
     * 失败口径：收纳失败**不改关闭语义**（数据已提交，句柄照样释放），但错误码**如实上浮** ——
     *   盘满 / 拿不到 32 连续簇 / 世代冲突（`TXN_CONFLICT`）都是真实故障，静默吞掉就再也看不见
     *   （本项目纪律：不静默）。缓冲容量不足同样如实报 `BUFFER_TOO_SMALL`，不"悄悄不收纳"。
     */
    ctx = stfs_meta_ctx_of(slot->volume);
    if (ctx != NULL && ctx->pack_scratch != NULL && slot->has_parent != 0u &&
        ctx->read_only == 0u &&
        (ctx->txn.state == (uint32_t)STFS_META_TXN_IDLE ||
         ctx->txn.state == (uint32_t)STFS_META_TXN_COMMITTED)) {
        rc = stfs_meta_pack_absorb(slot->volume, &slot->parent, ctx->pack_scratch,
                                   ctx->pack_scratch_bytes, 0u, &absorbed);
        /* B2 裁定：关闭触发的是全卷收纳；API 本身仍保持“指定目录”契约。 */
        if (rc == STFS_OK && (slot->parent.a != 0u || slot->parent.b != 0u)) {
            stfs_subject_t root;
            uint32_t more = 0u;
            (void)memset(&root, 0, sizeof(root));
            root.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
            rc = stfs_meta_pack_absorb(slot->volume, &root, ctx->pack_scratch,
                                       ctx->pack_scratch_bytes, 0u, &more);
            absorbed += more;
        }
        if (rc == STFS_OK) {
            /*
             * ★ 2026-11-13 回退说明（设计裁定 2）：这里曾有一版「先快照再逐个收」的加固，**已回退**。
             *   它消除的隐患（遍历期间持主体表内指针、而 absorb 会改写表）是真的，但**不是 P1 根因**
             *   —— 真根因是「枚举把**目录块主体**当成目录」（见 `dir.c::dir_row_is_directory`）。
             *   按约定：**没有能红的判据的改动不进核心路径**。将来若要让它回来，须带一条能红的判据单独一批。
             */
            for (di = 0u; di < ctx->subject_table.head.count; di++) {
                const stfs_meta_subject_entry_t *drow = &ctx->subject_table.entries[di];
                uint32_t more = 0u;

                if (stfs_meta_dir_row_is_directory(drow) == 0 ||
                    (drow->subject.a == slot->parent.a && drow->subject.b == slot->parent.b)) {
                    continue;   /* 真目录才收；块主体（a 带 2^62 位）必须排除（P1 根因） */
                }
                rc = stfs_meta_pack_absorb(slot->volume, &drow->subject, ctx->pack_scratch,
                                           ctx->pack_scratch_bytes, 0u, &more);
                absorbed += more;
                if (rc != STFS_OK) {
                    break;
                }
            }
        }
    }
    stfs_meta_slot_free(slot);
    return rc;
}

/** 取"本句柄所在目录的属性记录"（需要 parent+attrs_slot 有效）。 */
static stfs_status_t file_attr_load(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                    stfs_file_attrs_t *out, stfs_meta_dirview_t *dv,
                                    stfs_meta_dir_head_t *dh, uint8_t *buf, uint32_t *got,
                                    stfs_subject_t *out_chunk_subject)
{
    uint32_t ci = 0u;
    stfs_subject_t cs;
    stfs_status_t rc;

    if (slot == NULL || slot->has_parent == 0u) {
        return STFS_ERR_NOT_SUPPORTED;      /* v1：未知父目录 ⇒ 无法定位属性记录（不猜） */
    }
    /*
     * 条目可能在**链上任意一块**：按 (主体, 属性槽) 定位它所在的块，而不是假定末块。
     * 旧做法（读末块 + 直接按下标取槽）在块链下会读到别的块的空槽，且会把末块内容
     * 写进目录自身主体的对象里（链错乱）。
     */
    /*
     * ★一次走链（2026-11-11 性能批）：旧版先 find_chunk_of_entry（走一遍链、把命中块读进 buf），
     *   再 load_chunk（把**同一块**又读一遍）⇒ 一次属性读取付两份等价的设备读。
     *   find 返回时 buf 里已经是那一块，缺的只是块头/主体/长度 ⇒ 合并入口一并带回。
     *   判据不变：同一个 dir_chunk_load、同一个 dirhead_validate，只是不再读第二次。
     */
    rc = stfs_meta_dir_find_chunk_loaded(volume, &slot->parent, &slot->subject,
                                        slot->attrs_slot, &ci, buf, dh, &cs, got);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_chunk_subject != NULL) {
        *out_chunk_subject = cs;
    }
    rc = stfs_meta_dirview_init(dv, stfs_meta_dirhead_entries(buf), dh->entry_bytes,
                               dh->entry_cap);
    if (rc != STFS_OK) {
        return rc;
    }
    return stfs_meta_attrs_area_get(buf + dh->attrs_off, dh->attrs_cap, slot->attrs_slot, out);
}

stfs_status_t stfs_meta_file_get_attr(stfs_handle_t volume, stfs_handle_t handle,
                                      uint32_t bypass_cache, stfs_file_attrs_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    uint32_t got = 0u;

    if (out == NULL || ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;
    }
    (void)bypass_cache;   /* v1 每次都重读父目录载荷 ⇒ "绕过缓存"天然成立（不假装有缓存） */
    if (out->struct_size != STFS_META_ATTR_REC_BYTES) {
        out->struct_size = STFS_META_ATTR_REC_BYTES;   /* 出参尺寸由本层负责置好 */
    }
    return file_attr_load(volume, slot, out, &dv, &dh, ctx->obj_scratch, &got, NULL);
}

stfs_status_t stfs_meta_file_set_attr(stfs_handle_t volume, stfs_handle_t handle,
                                     const stfs_file_attrs_patch_t *patch,
                                     stfs_subject_t *affected, uint32_t *affected_count)
{
    const uint64_t k_known = (uint64_t)STFS_ATTR_PATCH_SIZE_BYTES |
                             (uint64_t)STFS_ATTR_PATCH_COMPRESSION |
                             (uint64_t)STFS_ATTR_PATCH_ENCRYPTION |
                             (uint64_t)STFS_ATTR_PATCH_CREATED_NS |
                             (uint64_t)STFS_ATTR_PATCH_MODIFIED_NS |
                             (uint64_t)STFS_ATTR_PATCH_ACCESSED_NS |
                             (uint64_t)STFS_ATTR_PATCH_NTFS_ATTRS |
                             (uint64_t)STFS_ATTR_PATCH_CLASS;
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dirview_t dv;
    stfs_subject_t chunk_subj;   /* 条目所在块的主体（≠ 目录自身主体） */
    stfs_meta_dir_head_t dh;
    stfs_file_attrs_t at;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint32_t got = 0u;
    stfs_status_t rc;

    if (patch == NULL || ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((patch->mask & ~k_known) != 0u) {
        return STFS_ERR_INVALID_ARG;        /* 未定义位 ⇒ 不猜 */
    }
    if ((patch->mask & (uint64_t)STFS_ATTR_PATCH_SIZE_BYTES) != 0u) {
        return STFS_ERR_NOT_SUPPORTED;      /* 改尺寸必须有数据路径（v1 未实现，不假装） */
    }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    buf = ctx->obj_scratch;
    rc = file_attr_load(volume, slot, &at, &dv, &dh, buf, &got, &chunk_subj);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 逐位应用（只改 mask 中置位的字段） */
    if ((patch->mask & (uint64_t)STFS_ATTR_PATCH_COMPRESSION) != 0u) {
        at.compression = patch->compression;
    }
    if ((patch->mask & (uint64_t)STFS_ATTR_PATCH_ENCRYPTION) != 0u) {
        at.encryption = patch->encryption;
    }
    if ((patch->mask & (uint64_t)STFS_ATTR_PATCH_CREATED_NS) != 0u) {
        at.created_ns = patch->created_ns;
    }
    if ((patch->mask & (uint64_t)STFS_ATTR_PATCH_MODIFIED_NS) != 0u) {
        at.modified_ns = patch->modified_ns;
    }
    if ((patch->mask & (uint64_t)STFS_ATTR_PATCH_ACCESSED_NS) != 0u) {
        at.accessed_ns = patch->accessed_ns;
    }
    if ((patch->mask & (uint64_t)STFS_ATTR_PATCH_NTFS_ATTRS) != 0u) {
        at.ntfs_attrs = patch->ntfs_attrs;
    }
    if ((patch->mask & (uint64_t)STFS_ATTR_PATCH_CLASS) != 0u) {
        at.class_ = patch->class_;
    }
    rc = stfs_meta_attrs_area_put(buf + dh.attrs_off, dh.attrs_cap, slot->attrs_slot, &at);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &chunk_subj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)slot->parent.a, 0u, 0u, buf, got);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        return rc;
    }
    if (affected != NULL && affected_count != NULL) {
        affected[0] = slot->parent;
        *affected_count = 1u;
    } else if (affected_count != NULL) {
        *affected_count = 1u;
    }
    return STFS_OK;
}

typedef struct stfs_meta_file_seek_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
    stfs_cluster_t mfirst[FILE_CHAIN_MAX_SEGS];
    uint32_t mlen[FILE_CHAIN_MAX_SEGS];
} stfs_meta_file_seek_work_t;

static int64_t stfs_meta_file_seek_impl(stfs_handle_t volume, stfs_handle_t handle, int64_t offset,
                            uint32_t whence, stfs_meta_file_seek_work_t *ws);

int64_t stfs_meta_file_seek(stfs_handle_t volume, stfs_handle_t handle, int64_t offset,
                            uint32_t whence)
{
    stfs_meta_context_t *work_ctx;
    stfs_meta_file_seek_work_t *ws;
    uint32_t mark;
    int64_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (stfs_meta_file_seek_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_file_seek_impl(volume, handle, offset, whence, ws);
    work_ctx->work_used = mark;
    return result;
}

static int64_t stfs_meta_file_seek_impl(stfs_handle_t volume, stfs_handle_t handle, int64_t offset,
                            uint32_t whence, stfs_meta_file_seek_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_file_attrs_t at;
    int64_t base = 0;

    if (ctx == NULL) {
        return (int64_t)STFS_ERR_INVALID_HANDLE;
    }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return (int64_t)STFS_ERR_INVALID_HANDLE;
    }
    switch (whence) {
    case (uint32_t)STFS_SEEK_SET:
        base = 0;
        break;
    case (uint32_t)STFS_SEEK_END: {
        /* 尺寸以**属性记录**为权威（§5.14 B 节） */
        stfs_meta_dirview_t dv;
        stfs_meta_dir_head_t dh;
        uint32_t got = 0u;
        if (ctx->obj_scratch == NULL) {
            return (int64_t)STFS_ERR_INVALID_HANDLE;
        }
        at.struct_size = STFS_META_ATTR_REC_BYTES;
        if (stfs_meta_file_get_attr(volume, handle, 1u, &at) != STFS_OK) {
            return (int64_t)STFS_ERR_NOT_FOUND;
        }
        (void)dv; (void)dh; (void)got;
        base = (int64_t)at.size_bytes;
        break;
    }
    case (uint32_t)STFS_SEEK_CURRENT:
        /* 本面**无位置状态**（当前位置由调用方保持）⇒ 如实不支持，不假装有 */
        return (int64_t)STFS_ERR_NOT_SUPPORTED;
    case (uint32_t)STFS_SEEK_DATA_CLUSTER: {
        /*
         * `whence == STFS_SEEK_DATA_CLUSTER` 时 `offset` 以**簇号**为单位（stfs.h:1611）。
         * 推导：返回"该数据块首字节的文件偏移"——这是本面唯一能给、且不发明第二种坐标系的答案。
         * 载荷内布局没有独立数据簇 ⇒ 如实 `NOT_SUPPORTED`；链上没有该簇 ⇒ `NOT_FOUND`。
         */

        uint32_t got = 0u;
        uint32_t i;
        uint32_t cap;
        stfs_gen_t gen = 0u;
        stfs_meta_file_head_t fh;

        if (offset <= 0) {
            return (int64_t)STFS_ERR_INVALID_ARG;   /* 0 是"无块"哨兵，不是可寻址的簇 */
        }
        for (i = 0u; i < sizeof(ws->fbuf); i++) { ws->fbuf[i] = 0u; }
        if (stfs_meta_subject_read(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got,
                                   &gen) != STFS_OK ||
            stfs_meta_filehead_validate(ws->fbuf, got, &fh) != STFS_OK) {
            return (int64_t)STFS_CORRUPT_CODE();
        }
        if (fh.first_blk == 0u) {
            return (int64_t)STFS_ERR_NOT_SUPPORTED;
        }
        cap = file_block_cap(ctx);
        if (cap == 0u) {
            return (int64_t)STFS_ERR_NOT_SUPPORTED;
        }
        if (file_head_is_v2(&fh) != 0u) {
            /*
             * ★ v2：**位置查询也由映射给出**（P1：位置为权威）。顺链找簇在崩溃窗口内会跟着
             *   旧末块的 next 走到"待提交的新块"上去 —— 那不是旧文件的位置；映射里没有该簇
             *   ⇒ 如实 `NOT_FOUND`（不发明第二种坐标系）。
             */


            uint32_t mn = 0u;
            uint32_t k = 0u;
            uint32_t want = (uint32_t)offset;

            if (file_map_load_all(ctx, fh.map_blk, fh.block_count, ws->mfirst, ws->mlen,
                                  (uint32_t)FILE_CHAIN_MAX_SEGS, &mn) != STFS_OK) {
                return (int64_t)STFS_CORRUPT_CODE();
            }
            for (i = 0u; i < mn; i++) {
                if (want >= ws->mfirst[i] && want < ws->mfirst[i] + ws->mlen[i]) {
                    uint32_t blk = k + (want - ws->mfirst[i]);

                    return (int64_t)((uint64_t)blk * (uint64_t)cap);
                }
                k += ws->mlen[i];
            }
            return (int64_t)STFS_ERR_NOT_FOUND;
        }
        /* 批 R1-v1退役："按 next_blk 走链找簇→文件偏移"的分支已删除（独立簇必有映射）。 */
        return (int64_t)STFS_ERR_NOT_FOUND;
    }
    default:
        return (int64_t)STFS_ERR_INVALID_ARG;
    }
    if (offset < 0 && base == 0) {
        return (int64_t)STFS_ERR_INVALID_ARG;      /* 负偏移越过文件头 ⇒ 拒 */
    }
    {
        int64_t pos = base + offset;
        if (pos < 0) {
            return (int64_t)STFS_ERR_INVALID_ARG;
        }
        return pos;
    }
}

/*
 * R1 v2 groundwork: position-map (extent run) record codec.
 * ★ B8（统一放宽）：**段首簇号是地址域 ⇒ u64**；段长 `len` 是计数域 ⇒ 仍是 u32。
 *
 * Layout (little-endian; fixed 8-byte header + STFS_META_FILE_MAP_RUN_BYTES per run):
 *   [0..3]              magic   = 'NRUN'
 *   [4..7]              run_count (u32)
 *   [8+12i .. 15+12i]   first_cluster (u64)
 *   [16+12i .. 19+12i]  run_length (u32, clusters)
 * 记录上限 = `STFS_META_FILE_MAP_BYTES` = 8 + 12 × `STFS_META_MAP_MAX_RUNS` ⇒ 零动态分配（INV-2）。
 * `STFS_META_MAP_MAX_RUNS` / `STFS_META_FILE_MAP_MAGIC` 只在 `meta.h` 定义一处（本文件不复刻）。
 */
static uint32_t file_map_encode(uint8_t *out, uint32_t out_cap, const stfs_cluster_t *first,
                                const uint32_t *len, uint32_t n)
{
    uint32_t i;

    if (out == NULL || first == NULL || len == NULL || n > STFS_META_MAP_MAX_RUNS) {
        return 0u;
    }
    if (out_cap < 8u + STFS_META_FILE_MAP_RUN_BYTES * n) {
        return 0u;
    }
    file_wr_u32(out, STFS_META_FILE_MAP_MAGIC);
    file_wr_u32(out + 4u, n);   /* run_count as u32 (no u16 helper in this layer) */
    for (i = 0u; i < n; i++) {
        file_wr_u64(out + 8u + STFS_META_FILE_MAP_RUN_BYTES * i, first[i]);
        file_wr_u32(out + 8u + STFS_META_FILE_MAP_RUN_BYTES * i + 8u, len[i]);
    }
    return 8u + STFS_META_FILE_MAP_RUN_BYTES * n;
}

static uint32_t file_map_decode(const uint8_t *in, uint32_t in_len, stfs_cluster_t *first,
                                uint32_t *len, uint32_t cap, uint32_t *n_out)
{
    uint32_t n;
    uint32_t i;

    if (in == NULL || first == NULL || len == NULL || n_out == NULL || in_len < 8u) {
        return 0u;
    }
    if (file_rd_u32(in) != STFS_META_FILE_MAP_MAGIC) {
        return 0u;
    }
    n = file_rd_u32(in + 4u);
    if (n > cap || in_len != 8u + STFS_META_FILE_MAP_RUN_BYTES * n) {
        return 0u;
    }
    for (i = 0u; i < n; i++) {
        first[i] = file_rd_u64(in + 8u + STFS_META_FILE_MAP_RUN_BYTES * i);
        len[i] = file_rd_u32(in + 8u + STFS_META_FILE_MAP_RUN_BYTES * i + 8u);
    }
    *n_out = n;
    return 8u + STFS_META_FILE_MAP_RUN_BYTES * n;
}

/*
 * ★ B1（段表链化）：映射块的**容器余量 trailer**（《段表链化-设计说明》§2/§3）。
 *
 * 位置：映射块**载荷末端固定 32 B**（载荷偏移 `payload_bytes − 32` = 4056，即整簇最后 32 B）。
 * 为什么放这里：载荷 = `payload_bytes`(4088) − 块头(16) = 4072 B，而 NRUN 记录最多只用
 * `STFS_META_FILE_MAP_BYTES`(1544) B ⇒ 余量 2528 B 足够，**不动块头、不动几何** ✓
 * （NRUN 区结束于载荷 1560，与本 32 B 无重叠 ✓）。
 * 字段（小端，逐字节固定；**没有版本号、没有版本判别分支**）：
 *   [0..3]   magic 'MSC1'          [4..7]  flags（bit0 = LAST 末片，其余位必须 0）
 *   [8..15]  next_map_blk (u64)    [16..19] shard_index
 *   [20..23] runs_before           [24..31] reserved（必须 0）
 * 为什么**不加**自带校验和：30 层簇头 CRC32C 已覆盖**整簇**（含本 32 B）⇒ 再算一份是重复校验。
 * **无旧兼容**（本批口径）：缺 trailer（无 magic）或 trailer 不合法 ⇒ **一律 `CORRUPT`**；
 * 不存在"缺 trailer 就当单分片链"的缺省语义 ✗。写侧**每个映射块一律带 trailer** ⇒
 * 盘上只有**一种被写出的格式** ✓（单一格式，不加版本号、不做版本判别分支）。
 */
#define FILE_MAP_TRAILER_BYTES 32u
#define FILE_MAP_TR_OFF_MAGIC  0u
#define FILE_MAP_TR_OFF_FLAGS  4u
#define FILE_MAP_TR_OFF_NEXT   8u
#define FILE_MAP_TR_OFF_SHARD  16u
#define FILE_MAP_TR_OFF_BEFORE 20u
#define FILE_MAP_TR_OFF_RSV    24u
/** 'M' 'S' 'C' '1' 按小端 u32 存（与 NRUN 的 `STFS_META_FILE_MAP_MAGIC` 同一写法）。 */
#define FILE_MAP_TRAILER_MAGIC 0x3143534Du
/** trailer `flags` 的唯一位：本片是末片。 */
#define FILE_MAP_TR_FLAG_LAST  1u

/** trailer 的编（写侧唯一实现；`b` 必须是 `FILE_MAP_TRAILER_BYTES` 大）。 */
static void file_map_trailer_put(uint8_t *b, uint32_t flags, stfs_cluster_t next_blk,
                                 uint32_t shard_index, uint32_t runs_before)
{
    memset(b, 0, (size_t)FILE_MAP_TRAILER_BYTES);
    file_wr_u32(b + FILE_MAP_TR_OFF_MAGIC, FILE_MAP_TRAILER_MAGIC);
    file_wr_u32(b + FILE_MAP_TR_OFF_FLAGS, flags);
    file_wr_u64(b + FILE_MAP_TR_OFF_NEXT, next_blk);
    file_wr_u32(b + FILE_MAP_TR_OFF_SHARD, shard_index);
    file_wr_u32(b + FILE_MAP_TR_OFF_BEFORE, runs_before);
    file_wr_u64(b + FILE_MAP_TR_OFF_RSV, 0u);
}

/**
 * trailer 的解。`*has = 0` ⇒ 本 32 B 不是 trailer（无 magic）⇒ 出参取缺省
 * （flags=0 / next=0 / shard_index=0 / runs_before=0 / reserved=0）；调用方
 * `file_map_shard_read` 据此**判 `CORRUPT`**（无旧兼容：缺 trailer 不再按单分片链解释 ✗）。
 */
static void file_map_trailer_get(const uint8_t *b, uint32_t *has, uint32_t *flags,
                                 stfs_cluster_t *next_blk, uint32_t *shard_index,
                                 uint32_t *runs_before, uint32_t *reserved)
{
    *has = (file_rd_u32(b + FILE_MAP_TR_OFF_MAGIC) == FILE_MAP_TRAILER_MAGIC) ? 1u : 0u;
    if (*has == 0u) {
        *flags = 0u;
        *next_blk = 0u;
        *shard_index = 0u;
        *runs_before = 0u;
        *reserved = 0u;
        return;
    }
    *flags = file_rd_u32(b + FILE_MAP_TR_OFF_FLAGS);
    *next_blk = file_rd_u64(b + FILE_MAP_TR_OFF_NEXT);
    *shard_index = file_rd_u32(b + FILE_MAP_TR_OFF_SHARD);
    *runs_before = file_rd_u32(b + FILE_MAP_TR_OFF_BEFORE);
    /* `reserved`（u64）只用来判"有没有藏野数据"（判据 B 的一部分：必须 0）⇒ 只回 u32 低位，
     * 高位在下面按字节或进同一个非零判据。 */
    *reserved = file_rd_u32(b + FILE_MAP_TR_OFF_RSV) |
                file_rd_u32(b + FILE_MAP_TR_OFF_RSV + 4u);
}

/** trailer 的**读**唯一入口（簇内字节范围读，带 30 层簇头 CRC32C 校验 ⇒ trailer 被 CRC 覆盖 ✓）。 */
static stfs_status_t file_map_trailer_load(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                           uint32_t *has, uint32_t *flags,
                                           stfs_cluster_t *next_blk, uint32_t *shard_index,
                                           uint32_t *runs_before, uint32_t *reserved)
{
    uint8_t tr[FILE_MAP_TRAILER_BYTES];
    stfs_status_t rc;

    if (ctx->payload_bytes < FILE_MAP_TRAILER_BYTES) {
        STFS_RET_CORRUPT();               /* 簇装不下 trailer ⇒ 本布局不成立 */
    }
    rc = file_block_io(ctx, map_blk, ctx->payload_bytes - FILE_MAP_TRAILER_BYTES,
                       FILE_MAP_TRAILER_BYTES, tr, NULL, (uint32_t)STFS_VERIFY_CRC32C);
    if (rc != STFS_OK) {
        return rc;
    }
    file_map_trailer_get(tr, has, flags, next_blk, shard_index, runs_before, reserved);
    return STFS_OK;
}

/**
 * trailer 的**写**唯一入口。写侧纪律（单一格式）：**每个新写出的映射块一律带 trailer**；
 * 单分片时就是 `LAST / next=0 / shard_index=0 / runs_before=0`（旧卷逐字节语义不变 ✓）。
 */
static stfs_status_t file_map_trailer_store(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                           uint32_t flags, stfs_cluster_t next_blk,
                                           uint32_t shard_index, uint32_t runs_before)
{
    uint8_t tr[FILE_MAP_TRAILER_BYTES];

    if (ctx->payload_bytes < FILE_MAP_TRAILER_BYTES) {
        STFS_RET_CORRUPT();
    }
    file_map_trailer_put(tr, flags, next_blk, shard_index, runs_before);
    /* 部分写 ⇒ 本层读-改-写并重算 30 层簇头 CRC（与块头/数据部分写同一路径 ✓） */
    return file_block_io(ctx, map_blk, ctx->payload_bytes - FILE_MAP_TRAILER_BYTES,
                         FILE_MAP_TRAILER_BYTES, NULL, tr, 0u);
}

/**
 * ★ B1（段表链化）**写侧唯一实现**：把一条段表按 `STFS_META_MAP_MAX_RUNS`（128）切片，
 * 逐片写映射块并串链（《段表链化-设计说明》§4/§7/§8）。
 *
 * 为什么要有这一个函数：链化后"一个映射块装 128 段"不再是**容量墙**，而只是**切片粒度** ⇒
 *   发射一条链只该有**一处**实现。本函数按切片顺序**顺序发射**，**不读链** —— 链遍历（读/校验/
 *   释放）仍只在 `file_map_iter_*` 一处（设计§9 单一推导点）✓，写侧不复刻遍历逻辑 ✗。
 *
 * 形态（判据 A/C/D 因此逐条成立）：
 *   · `n ≤ 128` ⇒ **恰好一个**映射块：`LAST / next=0 / shard_index=0 / runs_before=0`
 *     （效率要求：**不得**回归成多块 ✓）；
 *   · `n > 128` ⇒ `⌈n/128⌉` 片：非末片**恰 128 段**、末片 1..128 段；`shard_index` 自 0 起严格 +1、
 *     `runs_before` = 前序各片**段数之和**、`next_map_blk` 指向下一片；**只有末片**置 `LAST` 且
 *     `next=0` ✓；
 *   · 每片的映射块**块头**都带 `LAST` 块标记 —— 这是 `file_map_shard_read` 对"映射块形态"的既有
 *     判据。它与 trailer 的 `LAST` 是**两件事**：块头标记说"本块自己是一个完整映射块"（每片都
 *     必须置），trailer 的 `LAST` 说"本片是**链的末片**"（只有末片置）✓。
 *
 * CoW（设计§7）：**一律写新块**，本函数不读、不碰任何旧块 ⇒ 旧头 + 旧链在任何时刻**逐字节**
 *   描述旧版本 ✓；旧链的释放在调用方**提交成功之后**（`file_map_chain_release`）✓。
 *
 * 片块的落点：一次申请 `⌈n/128⌉` 个**连续**簇 ⇒ 失败回收是**一次**释放（O(1)、INV-2 零动态
 *   分配），且 `next_map_blk` 就是 `base + i + 1`（不需要任何片块记账数组）。**代价如实**：
 *   片块要求连续 ⇒ 卷上给不出连续 `k` 簇时报 `NO_SPACE`（`n ≤ 128` 时 k = 1 ⇒ 与链化前逐字相同 ✓）。
 *
 * 契约（错误码，设计§8）：
 *   · 成功 ⇒ `*out_map_blk` = 链首块号（文件头 `map_blk` 钉它）；
 *   · 失败 ⇒ **本函数负责**把已申请的片块**全部**归还（调用方零回收负担），返回：
 *       - `STFS_ERR_NO_SPACE`：片块申请不到（块耗尽 / 链写不下去）；
 *       - `STFS_ERR_CORRUPT`：链结构不成立（`n == 0`，或片内编码/几何装不下）；
 *       - 其它：如实上浮（存储层 / IO 错误）。
 *   · **绝不**返回半份映射：要么链首可用，要么一个片块都不留 ✓。
 */
typedef struct file_map_chain_emit_work {
    uint8_t mrec[STFS_META_FILE_MAP_BYTES];
    uint8_t mcomb[STFS_META_FILE_BLOCKHEAD_BYTES + STFS_META_FILE_MAP_BYTES];
} file_map_chain_emit_work_t;

static stfs_status_t file_map_chain_emit_impl(stfs_meta_context_t *ctx, const stfs_cluster_t *first,
                                         const uint32_t *len, uint32_t n,
                                         stfs_cluster_t *out_map_blk, file_map_chain_emit_work_t *ws);

static stfs_status_t file_map_chain_emit(stfs_meta_context_t *ctx, const stfs_cluster_t *first,
                                         const uint32_t *len, uint32_t n,
                                         stfs_cluster_t *out_map_blk)
{
    stfs_meta_context_t *work_ctx;
    file_map_chain_emit_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = ctx;
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_map_chain_emit_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_map_chain_emit_impl(ctx, first, len, n, out_map_blk, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_map_chain_emit_impl(stfs_meta_context_t *ctx, const stfs_cluster_t *first,
                                         const uint32_t *len, uint32_t n,
                                         stfs_cluster_t *out_map_blk, file_map_chain_emit_work_t *ws)
{
    uint8_t mhdr[STFS_META_FILE_BLOCKHEAD_BYTES];


    stfs_cluster_t base = 0u;
    uint32_t shards;
    uint32_t i;
    stfs_status_t rc;

    if (out_map_blk == NULL || first == NULL || len == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_map_blk = 0u;
    if (n == 0u) {
        STFS_RET_CORRUPT();               /* 空段表 ⇒ 链结构不成立（防御：上游 nblocks ≥ 1） */
    }
    shards = n / (uint32_t)STFS_META_MAP_MAX_RUNS +
             ((n % (uint32_t)STFS_META_MAP_MAX_RUNS) != 0u ? 1u : 0u);
    rc = stfs_meta_alloc_clusters(ctx, shards, (uint32_t)STFS_ST_PURPOSE_NORMAL, &base);
    if (rc != STFS_OK) {
        return rc;                             /* 块耗尽 ⇒ `NO_SPACE`（存储层如实给码，不发明） */
    }
    for (i = 0u; i < shards; i++) {
        uint32_t off = i * (uint32_t)STFS_META_MAP_MAX_RUNS;   /* = runs_before：前序各片段数和 ✓ */
        uint32_t cnt = n - off;
        uint32_t tr_flags;
        stfs_cluster_t tr_next;
        uint32_t enc;
        stfs_st_io_result_t mres;

        if (cnt > (uint32_t)STFS_META_MAP_MAX_RUNS) {
            cnt = (uint32_t)STFS_META_MAP_MAX_RUNS;            /* 非末片**恰** 128 段 ✓ */
        }
        enc = file_map_encode(ws->mrec, (uint32_t)sizeof(ws->mrec), first + off, len + off, cnt);
        if (enc == 0u ||
            (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + enc > ctx->payload_bytes) {
            rc = STFS_ERR_CORRUPT;             /* 片内 ≤128 段 ⇒ 编码不可能失败；装不下 ⇒ 布局不成立 */
            break;
        }
        tr_flags = (i + 1u == shards) ? (uint32_t)FILE_MAP_TR_FLAG_LAST : 0u;
        tr_next = (i + 1u == shards) ? 0u : (stfs_cluster_t)(base + (stfs_cluster_t)i + 1u);
        /* 块头 + NRUN 记录合成**一次**载荷写（与链化前的单块写法逐字相同 ✓） */
        file_blockhead_put(mhdr, FILE_BH_V2, 0u, enc, (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST);
        memcpy(ws->mcomb, mhdr, (size_t)STFS_META_FILE_BLOCKHEAD_BYTES);
        memcpy(ws->mcomb + STFS_META_FILE_BLOCKHEAD_BYTES, ws->mrec, (size_t)enc);
        memset(&mres, 0, sizeof(mres));
        mres.struct_size = (uint32_t)sizeof(mres);
        rc = stfs_st_cluster_write_headed(ctx->storage_handle, (stfs_cluster_t)(base + i), NULL, 0u,
                                          ws->mcomb, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + enc,
                                          (uint32_t)STFS_ST_PURPOSE_NORMAL, &mres);
        if (rc != STFS_OK) {
            break;
        }
        /* trailer 的**唯一**写入口（每个新写出的映射块**一律**带 trailer ✓） */
        rc = file_map_trailer_store(ctx, (stfs_cluster_t)(base + i), tr_flags, tr_next, i, off);
        if (rc != STFS_OK) {
            break;
        }
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_object_free(ctx, base, shards);   /* 失败 ⇒ 一个片块都不留（绝不半份映射） */
        return rc;
    }
    *out_map_blk = base;
    return STFS_OK;
}

/** 一个映射**分片**（= 一个映射块）解码后的全部内容。 */
typedef struct file_map_shard {
    stfs_cluster_t blk;                          /* 本分片的映射块簇号 */
    uint32_t used;                               /* NRUN 记录字节数（= 8 + 12 × n） */
    uint32_t n;                                  /* 本片段数（1..STFS_META_MAP_MAX_RUNS） */
    stfs_cluster_t first[STFS_META_MAP_MAX_RUNS];
    uint32_t len[STFS_META_MAP_MAX_RUNS];
    uint32_t trailer_has;                        /* 0 = 旧卷缺省（单分片链） */
    uint32_t flags;
    stfs_cluster_t next_blk;
    uint32_t shard_index;
    uint32_t runs_before;
    uint32_t reserved;                           /* 判据 B'：必须 0（不得藏野数据） */
} file_map_shard_t;

/**
 * 段表链**遍历游标**：`runs_bound` = 遍历上界（判据 F）。
 *   · 全链遍历的消费者把 `runs_bound` 置为文件头的 `block_count`（判据 E/F 的口径：
 *     每片 ≥1 段、每段 ≥1 簇 ⇒ 分片数 ≤ 段数 ≤ Σ段长 = `block_count` ⇒ **有界、必停** ✓）；
 *   · `runs_bound == 0` ⇒ **只读首片**（链化前"一个映射块装完 128 段"的语义，128 项缓冲面用）。
 * `runs_seen` = 已遍历**段数**（判据 D 的右值）；`len_seen` = 已遍历**段长之和**（判据 E 的累加量）。
 */
typedef struct file_map_iter {
    stfs_meta_context_t *ctx;
    stfs_cluster_t next_blk;
    uint32_t shards_seen;
    uint64_t runs_seen;
    uint64_t len_seen;
    uint64_t runs_bound;
} file_map_iter_t;

static void file_map_iter_init(file_map_iter_t *it, stfs_meta_context_t *ctx,
                               stfs_cluster_t map_blk, uint64_t runs_bound)
{
    memset(it, 0, sizeof(*it));
    it->ctx = ctx;
    it->next_blk = map_blk;
    it->runs_bound = runs_bound;
}

/**
 * 读并解码**一个映射块（分片）**（映射块读入的**唯一实现**）。
 *
 * 判据（任一不符 ⇒ `CORRUPT`，**绝不**返回半份映射）——与链化前**逐字相同**：
 *   · 映射块自己的块头必须是**合法 v2 块头**（T12：`[used][flags][crc][reserved]`，**没有 next**
 *     字段可查；`crc` 由 `file_blockhead_get` 自校验 ✓）且带"末块"标记（它是单块文件对象，
 *     位置已由文件头 `map_blk` 钉死 ⇒ 标记只是形态自洽，不是定位依据 ✓）；
 *   · 记录长度 `used` 必须能装进本簇载荷（`used <= payload_bytes − 16`）且 ≤ 记录上限；
 *   · 解码必须**恰好**吃掉 `used` 字节（多一字节少一字节都算结构损坏）；
 *   · 段数 ≥ 1 且**每段长度 > 0**（0 长度段会让"块序"出现空洞）。
 * ★ B1（段表链化）：同一块里再把 trailer 解出来，并在**本函数**接入与"单片形态"有关的判据 ——
 *   无旧兼容（缺 trailer ⇒ `CORRUPT`）、B（`flags` 只允许 bit0 且 `reserved` == 0）、
 *   A 双向（`LAST` ⇔ `next_map_blk == 0`，含补集臂）。与"已遍历多少片/多少段"有关的
 *   判据 C–F 在 `file_map_iter_next`（链遍历的唯一实现）里接入（见《段表链化-设计说明》§5）。
 */
typedef struct file_map_shard_read_work {
    uint8_t buf[STFS_META_FILE_MAP_BYTES];
} file_map_shard_read_work_t;

STFS_STATIC_ASSERT(FILE_MAP_SHARD_LOAD_CAP == STFS_META_MAP_MAX_RUNS,
                   "装载器每块上限必须等于盘上单块容量（128）；128/256 错配在此编译失败");
STFS_STATIC_ASSERT(sizeof(((file_map_shard_read_work_t *)0)->buf) ==
                       8u + STFS_META_FILE_MAP_RUN_BYTES * FILE_MAP_SHARD_LOAD_CAP,
                   "分片读缓冲必须恰能容纳一个分片的编码（8 + 12×装载上限）");

static stfs_status_t file_map_shard_read_impl(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                         file_map_shard_t *sh, file_map_shard_read_work_t *ws);

static stfs_status_t file_map_shard_read(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                         file_map_shard_t *sh)
{
    stfs_meta_context_t *work_ctx;
    file_map_shard_read_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = ctx;
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_map_shard_read_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_map_shard_read_impl(ctx, map_blk, sh, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_map_shard_read_impl(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                         file_map_shard_t *sh, file_map_shard_read_work_t *ws)
{

    uint32_t used = 0u;
    uint32_t flags = 0u;
    uint32_t dec;
    uint32_t i;
    stfs_status_t rc;

    memset(sh, 0, sizeof(*sh));
    if (map_blk == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->payload_bytes <= STFS_META_FILE_BLOCKHEAD_BYTES) {
        STFS_RET_CORRUPT();               /* 簇装不下块头 ⇒ 本布局不成立 */
    }
    rc = file_block_read_hdr(ctx, map_blk, FILE_BH_V2, NULL, &used, &flags);
    if (rc != STFS_OK) {
        return rc;
    }
    if ((flags & STFS_META_FILE_BLOCK_FLAG_LAST) == 0u || used < 8u ||
        used > (uint32_t)sizeof(ws->buf) ||
        used > ctx->payload_bytes - STFS_META_FILE_BLOCKHEAD_BYTES) {
        STFS_RET_CORRUPT();
    }
    rc = file_block_io(ctx, map_blk, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, used, ws->buf, NULL,
                       (uint32_t)STFS_VERIFY_CRC32C);
    if (rc != STFS_OK) {
        return rc;
    }
    dec = file_map_decode(ws->buf, used, sh->first, sh->len, (uint32_t)FILE_MAP_SHARD_LOAD_CAP, &sh->n);
    if (dec != used || sh->n == 0u) {
        STFS_RET_CORRUPT();
    }
    for (i = 0u; i < sh->n; i++) {
        if (sh->len[i] == 0u) {
            STFS_RET_CORRUPT();           /* 0 长度段 ⇒ 块序有空洞 */
        }
    }
    rc = file_map_trailer_load(ctx, map_blk, &sh->trailer_has, &sh->flags, &sh->next_blk,
                               &sh->shard_index, &sh->runs_before, &sh->reserved);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * ★ B1 **无旧兼容**（本批口径，覆盖设计§6 的"旧卷按单分片链解释"）：映射块必须带**合法 trailer**。
     *   缺 magic（`trailer_has == 0`）⇒ `CORRUPT`，**没有**"缺 trailer 就当单分片链"的缺省语义 ✗。
     *   为什么放在这里：本函数是映射块（分片）解码的**唯一**实现（设计§9 单一推导点）⇒ 任何一条
     *   读链的路都先经这里，缺 trailer 不可能被漏过 ✓。
     */
    if (sh->trailer_has == 0u) {
        STFS_RET_CORRUPT();               /* 缺 trailer ⇒ 本布局不成立（无旧兼容） */
    }
    /*
     * ★ B1 判据 B（《段表链化-设计说明》§5）：trailer 的 `flags` **只允许 bit0（LAST）**，
     *   其余位必须为 0；`reserved`(u64) 必须为 0（不得藏野数据）。任一非零 ⇒ `CORRUPT`。
     *   （`reserved` 在 `file_map_trailer_get` 里按两个 u32 或起来回，非零即"藏了野数据" ✓。）
     */
    if ((sh->flags & ~(uint32_t)FILE_MAP_TR_FLAG_LAST) != 0u || sh->reserved != 0u) {
        STFS_RET_CORRUPT();               /* 判据 B：flags 越界位非 0 或 reserved 非 0 */
    }
    /*
     * ★ B1 判据 A（《段表链化-设计说明》§5）：trailer 的 LAST 与 `next_map_blk` 必须**双向一致** ——
     *   LAST 已置位 ⇒ `next_map_blk == 0`；`next_map_blk != 0` ⇒ LAST 必须未置位（两向互为逆否）。
     *   本批把**两个方向都接上**（原来只有第一臂）：缺 trailer 已在上面判死 ⇒ 这里 flags/next 均为
     *   盘上真值，"既不是末片、又没有下一片"= 断链 ⇒ `CORRUPT`（判据 A 的补集臂）。
     *   判据不满足 ⇒ `CORRUPT`（本函数既有损坏码，**不发明**新码）。
     *
     * 为什么放在**本函数**而不是 `file_map_validate`：后者校验的是映射**解出的数据段**
     * （`first[]/len[]`），根本不读映射块 trailer（`flags`/`next_map_blk` 在那里不可见）；
     * 而且它的两个调用方都先经 `file_map_load`，该函数在 `next_blk != 0` 时已先返回
     * `BUFFER_TOO_SMALL`（链更长 ⇒ 该面装不下）⇒ 判据 A 若放在 `file_map_validate` 里
     * **永不触发、也永不返回 `CORRUPT`**（死代码 ✗）。本函数是映射块（分片）解码的**唯一**
     * 实现（设计§9 单一推导点）⇒ 判据 A 只在这里接入，才真的对每一片生效 ✓。
     */
    if ((sh->flags & FILE_MAP_TR_FLAG_LAST) != 0u && sh->next_blk != 0u) {
        STFS_RET_CORRUPT();               /* 判据 A：LAST 置位却给出后继分片 ⇒ 双向不一致 */
    }
    if ((sh->flags & FILE_MAP_TR_FLAG_LAST) == 0u && sh->next_blk == 0u) {
        STFS_RET_CORRUPT();               /* 判据 A 补集臂：既非末片又无后继 ⇒ 断链 */
    }
    sh->blk = map_blk;
    sh->used = used;
    return STFS_OK;
}

/**
 * 取链上的下一片（**链遍历的唯一实现**，见《段表链化-设计说明》§9）。
 *
 * 终止性（判据 F）：`runs_seen` 每片至少 +1（解码判据要求每片 ≥1 段、每段 ≥1 簇）⇒
 * 只要 `runs_bound != 0`，最多遍历 `runs_bound` 片就停 ⇒ **有界、必停 ⇒ 无环可证** ✓。
 * 但"到上界就静默停"是**静默截断** ✗：到上界时链上若还有下一片 ⇒ `CORRUPT`。
 *
 * 本函数接入与"**已遍历多少片/多少段**"有关的判据（设计§5）：
 *   · C：`shard_index` == 已遍历分片数（自 0 起、严格 +1）；
 *   · D：`runs_before` == 已遍历段数之和；
 *   · E：全链 Σ段长 == `runs_bound`（= 文件头 `block_count`）：少了 = 断链、多了 = 越界 ⇒ `CORRUPT`；
 *   · F：`runs_seen` 达到 `runs_bound` 而链未结束 ⇒ `CORRUPT`。
 * 与"单片形态"有关的判据（A/B/无旧兼容）在 `file_map_shard_read` 里接入 ✓（不在这里重复）。
 */
static stfs_status_t file_map_iter_next(file_map_iter_t *it, file_map_shard_t *out, uint32_t *has)
{
    stfs_status_t rc;
    uint32_t i;

    *has = 0u;
    if (it->next_blk == 0u) {
        return STFS_OK;                        /* 链尾（或本来没有映射块） */
    }
    if (it->runs_bound == 0u && it->shards_seen != 0u) {
        return STFS_OK;                        /* 上界 0 = 只读首片（128 项缓冲面的语义） */
    }
    /*
     * ★ B1 判据 F：遍历上界 = `block_count`。走到这里 `next_blk != 0`（链上还有下一片）却
     *   已达上界 ⇒ 链比声明的块数还长（多了 = 越界）⇒ `CORRUPT`（**绝不**静默停下 ✗）。
     */
    if (it->runs_bound != 0u && it->runs_seen >= it->runs_bound) {
        STFS_RET_CORRUPT();               /* 判据 F：达到上界仍未结束 ⇒ 链结构不成立 */
    }
    rc = file_map_shard_read(it->ctx, it->next_blk, out);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * ★ B1 判据 C：`shard_index` 必须等于**已遍历分片数**（自 0 起、严格 +1）⇒ 环/重复块/跳号
     *   被序号抓住（`it->shards_seen` 尚未 +1，正是本片应有的序号）。
     */
    if ((uint64_t)out->shard_index != it->shards_seen) {
        STFS_RET_CORRUPT();               /* 判据 C：分片序号不连续 */
    }
    /*
     * ★ B1 判据 D：`runs_before` 必须等于**已遍历段数之和**（本片之前的段数）。
     */
    if ((uint64_t)out->runs_before != it->runs_seen) {
        STFS_RET_CORRUPT();               /* 判据 D：runs_before 与实际已遍历段数不符 */
    }
    /* 累加本片段长之和（判据 E 的累加量；每段 ≥1 已由 `file_map_shard_read` 判过 ✓） */
    for (i = 0u; i < out->n; i++) {
        it->len_seen += (uint64_t)out->len[i];
    }
    it->shards_seen += 1u;
    it->runs_seen += (uint64_t)out->n;
    it->next_blk = (out->trailer_has != 0u) ? out->next_blk : 0u;
    /*
     * ★ B1 判据 E：全链 Σ段长 **恰好等于** 文件头的 `block_count`（本游标口径 = `runs_bound`）——
     *   少了 = 断链 ⇒ `CORRUPT`；多了 = 越界 ⇒ `CORRUPT`。**绝不**静默截断 ✓。
     *   `runs_bound == 0`（只读首片面）时无"声明总数"可对，交 `file_map_validate` 的
     *   既有"Σ段长 == `fh->block_count`"判据回答（那条**一字未动** ✓）。
     */
    if (it->runs_bound != 0u) {
        if (it->len_seen > it->runs_bound) {
            STFS_RET_CORRUPT();           /* 判据 E：Σ段长越过 block_count ⇒ 越界 */
        }
        if (it->next_blk == 0u && it->len_seen != it->runs_bound) {
            STFS_RET_CORRUPT();           /* 判据 E：链尾 Σ段长 < block_count ⇒ 断链 */
        }
    }
    *has = 1u;
    return STFS_OK;
}

/**
 * 读并解码一个 v2 文件头的**位置映射块**（映射读入的**唯一实现**）。
 *
 * 为什么合成一处：v2 的映射要被三个面读（数据读路径、`extents` 度量、纯追加快路的探测）。
 * 三处各写一遍"读块头 + 校验 + 读记录 + 解码"就是三套语义，迟早漂移（本项目明令禁止）。
 *
 * 判据（任一不符 ⇒ `CORRUPT`，**绝不**返回半份映射）：逐条见 `file_map_shard_read`
 * （**与链化前逐字相同**，没有放松一条，也没有新增版本判别）。
 *
 * ★ B1（段表链化）演进注（2026-10-10）：本函数是**单分片装载器**（输出缓冲 = 128 项），
 *   链化后它只回答链的**首片**；当 trailer 说明**链上还有下一片**时，如实返回
 *   `BUFFER_TOO_SMALL`（"这个面装不下整条链"），**绝不**静默只给首片（那正是"静默截断" ✗）。
 *   整链的消费者（读者/校验/释放/度量/工具）走链感知面；本函数保留给 ≤128 段的单分片这一档。
 */
typedef struct file_map_load_work {
    file_map_shard_t sh;
} file_map_load_work_t;

static stfs_status_t file_map_load_impl(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                   stfs_cluster_t *first, uint32_t *len, uint32_t *out_n, file_map_load_work_t *ws);

static stfs_status_t file_map_load(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                   stfs_cluster_t *first, uint32_t *len, uint32_t *out_n)
{
    stfs_meta_context_t *work_ctx;
    file_map_load_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = ctx;
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_map_load_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_map_load_impl(ctx, map_blk, first, len, out_n, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_map_load_impl(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                   stfs_cluster_t *first, uint32_t *len, uint32_t *out_n, file_map_load_work_t *ws)
{
    file_map_iter_t it;

    uint32_t has = 0u;
    uint32_t i;
    stfs_status_t rc;

    if (map_blk == 0u || first == NULL || len == NULL || out_n == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_n = 0u;
    if (ctx->payload_bytes <= STFS_META_FILE_BLOCKHEAD_BYTES) {
        STFS_RET_CORRUPT();               /* 簇装不下块头 ⇒ 本布局不成立 */
    }
    file_map_iter_init(&it, ctx, map_blk, 0u);
    rc = file_map_iter_next(&it, &ws->sh, &has);
    if (rc != STFS_OK) {
        return rc;
    }
    if (has == 0u) {
        STFS_RET_CORRUPT();               /* 头给出了 map_blk 却读不出首片 ⇒ 自相矛盾 */
    }
    if (ws->sh.trailer_has != 0u && ws->sh.next_blk != 0u) {
        return STFS_ERR_BUFFER_TOO_SMALL;      /* 链更长 ⇒ 如实说"这个面装不下" ✓ */
    }
    for (i = 0u; i < ws->sh.n; i++) {
        first[i] = ws->sh.first[i];
        len[i] = ws->sh.len[i];
    }
    *out_n = ws->sh.n;
    return STFS_OK;
}

/**
 * ★ B1（段表链化）读侧：把**整条链**装进调用方缓冲（`cap` 项）—— 链感知装载器。
 *
 * 与 `file_map_load` 的区别：本函数把 `runs_bound` 传成**文件头的 `block_count`** ⇒ 迭代器
 * 会**沿链走到链尾**（而不是"只读首片"），并在途中启用判据 C/D/E/F（分片序号、runs_before、
 * Σ段长恰等 block_count、遍历上界）⇒ 读侧拿到的是**经过与写侧同一套判据校验过的整条段表**。
 *
 * 诚实面：链比 `cap` 还长 ⇒ 如实返回 `BUFFER_TOO_SMALL`（**绝不**只给前 `cap` 项 = 静默截断 ✗）。
 * 不占堆（INV-2 禁动态分配）：只用调用方给的缓冲 + 迭代器自身的游标。
 */
typedef struct file_map_load_all_work {
    file_map_shard_t sh;
} file_map_load_all_work_t;

static stfs_status_t file_map_load_all_impl(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                       uint64_t block_count,
                                       stfs_cluster_t *first, uint32_t *len, uint32_t cap,
                                       uint32_t *out_n, file_map_load_all_work_t *ws);

static stfs_status_t file_map_load_all(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                       uint64_t block_count,
                                       stfs_cluster_t *first, uint32_t *len, uint32_t cap,
                                       uint32_t *out_n)
{
    stfs_meta_context_t *work_ctx;
    file_map_load_all_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = ctx;
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_map_load_all_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_map_load_all_impl(ctx, map_blk, block_count, first, len, cap, out_n, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_map_load_all_impl(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                       uint64_t block_count,
                                       stfs_cluster_t *first, uint32_t *len, uint32_t cap,
                                       uint32_t *out_n, file_map_load_all_work_t *ws)
{
    file_map_iter_t it;

    uint32_t has = 0u;
    uint32_t n = 0u;
    uint32_t i;
    stfs_status_t rc;

    if (map_blk == 0u || first == NULL || len == NULL || out_n == NULL || cap == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_n = 0u;
    if (ctx->payload_bytes <= STFS_META_FILE_BLOCKHEAD_BYTES) {
        STFS_RET_CORRUPT();               /* 簇装不下块头 ⇒ 本布局不成立 */
    }
    file_map_iter_init(&it, ctx, map_blk, block_count);
    for (;;) {
        rc = file_map_iter_next(&it, &ws->sh, &has);
        if (rc != STFS_OK) {
            return rc;
        }
        if (has == 0u) {
            break;                             /* 链尾（判据 E 已在迭代器内对过 Σ段长 == block_count） */
        }
        if (ws->sh.n > cap - n) {
            return STFS_ERR_BUFFER_TOO_SMALL;  /* 缓冲装不下整条链 ⇒ 如实拒（不静默截断 ✗） */
        }
        for (i = 0u; i < ws->sh.n; i++) {
            first[n + i] = ws->sh.first[i];
            len[n + i] = ws->sh.len[i];
        }
        n += ws->sh.n;
    }
    if (n == 0u) {
        STFS_RET_CORRUPT();               /* 头给出了 map_blk 却一片都读不出 ⇒ 自相矛盾 */
    }
    *out_n = n;
    return STFS_OK;
}

/**
 * ★ T12：把"读并解码位置映射"这一个**唯一实现**暴露给需要它的调用方（工具侧的独立盘上校验）。
 *
 * 为什么导出：v2 的块头**没有 `next`**（T12 物理删除）⇒ 工具侧再想"按盘上结构独立走一遍数据"
 * 就必须拿**位置映射**当块序；而映射的盘上格式（NRUN 记录 + 映射块自己的块头）只该有**一份**
 * 解释代码 ✓（本项目明令禁止第二套实现：两处一旦漂移，"库说 OK / 盘上其实坏了"就再也没法分开）。
 * 于是工具侧不复刻格式、不重算块头 CRC，直接调本函数 ✓；语义与内部 `file_map_load` 完全一致。
 *
 * ★ B1（段表链化）演进注（2026-10-10）：**语义按上面的口径不变**（仍是"一个映射块"这一档），
 *   只在"链上还有下一片（trailer 的 `next_map_blk != 0`）"时**新增**一个诚实错误码
 *   `BUFFER_TOO_SMALL` —— 调用方给的是 128 项的段表缓冲，装不下整条链时**必须**拒绝，
 *   而不是只给首片（"只给首片"= 静默截断 ✗）。整链的公开访问器在其后的链化小步里落
 *   （`stfs_meta_file_map_walk`，遍历仍只在库内一处）。
 */
stfs_status_t stfs_meta_file_map_load(stfs_handle_t volume, stfs_cluster_t map_blk,
                                      stfs_cluster_t *first, uint32_t *len, uint32_t *out_n)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return file_map_load(ctx, map_blk, first, len, out_n);
}

/**
 * B1（段表链化）读侧：带容量的整链装载（公开面，add-only）。
 *
 * 为什么新增而不是改上面那个：`stfs_meta_file_map_load` 的契约是"一个映射块"（128 项缓冲面）
 * 且已冻结；改它等于改既有公开 API 的语义。链化后 >128 段的文件需要整条链的段表
 * （挂载期 alloc-truth 逐行核对就是这样的消费者）。
 *
 * 语义：从 map_blk 起沿链装载，最多 cap 项；block_count 传文件头的权威块数 => 途中过判据 C/D/E/F；
 * 装不下整条链 => 如实返回 BUFFER_TOO_SMALL（绝不只给前 cap 项 = 静默截断）。遍历仍只在库内一处。
 */
stfs_status_t stfs_meta_file_map_load_cap(stfs_handle_t volume, stfs_cluster_t map_blk,
                                          uint64_t block_count, stfs_cluster_t *first,
                                          uint32_t *len, uint32_t cap, uint32_t *out_n)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return file_map_load_all(ctx, map_blk, block_count, first, len, cap, out_n);
}

/**
 * ★ B1（段表链化）：释放**整条链**的映射块（可选连带它描述的数据簇）。
 *
 * 为什么单独一个函数：链化后"释放映射块"不再等于"释放一个簇" —— 整链的**每一个**片块都要归还，
 *   否则 N > 128 的旧版本每变一次映射就漏掉 `⌈N/128⌉ − 1` 个簇 ✗（设计要求：旧链的**所有**映射块
 *   在提交成功之后才释放）。
 *
 * 遍历走**单一推导点** `file_map_iter_next`（设计§9）—— 本函数**不**另写一套链遍历 ✓。
 *   `runs_bound = block_count`（文件头的权威块数）⇒ 判据 F 保证**有界必停**（无环可证）✓。
 *
 * 顺序纪律（与链化前的 `file_map_release` 一致）：逐片**先释放它描述的数据簇、再释放这一片自己的
 *   映射块** —— 片自己的位置在读到它时就已确定（`cur`），它的 `next` 也已取到游标里 ⇒ 顺序安全 ✓
 *   （"指针更新先于旧块释放"：片块必须活到它描述的数据簇都收回之后）。
 *
 * 失败口径（**宁可泄漏，绝不瞎猜**）：某片读不出 ⇒ 到此为止 —— 已成功读出的片**如实回收**，
 *   读不出的那片与它之后的片**原样留下**（猜簇号去释放可能损坏别的文件，比泄漏严重得多）。
 *   首片就读不出 ⇒ 只释放**链首**（它的位置由文件头给出，不是猜的）✓。
 *
 * @param free_runs 非 0 ⇒ 连带释放各片描述的数据簇（**旧版本回收**用）；
 *                  0 ⇒ **只**释放片块自己（**未提交的新链**回收用 —— 新链的数据簇归新头所有）。
 */
static void file_map_chain_release(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                   uint64_t block_count, uint32_t free_runs)
{
    file_map_iter_t it;
    file_map_shard_t sh;
    uint32_t has = 0u;
    stfs_status_t rc;

    if (map_blk == 0u || file_cluster_ok(ctx, map_blk) == 0u) {
        return;
    }
    file_map_iter_init(&it, ctx, map_blk, block_count);
    for (;;) {
        stfs_cluster_t cur = it.next_blk;
        uint32_t i;

        rc = file_map_iter_next(&it, &sh, &has);
        if (rc != STFS_OK || has == 0u) {
            break;
        }
        if (free_runs != 0u) {
            for (i = 0u; i < sh.n; i++) {
                (void)stfs_meta_object_free(ctx, sh.first[i], sh.len[i]);
            }
        }
        (void)stfs_meta_object_free(ctx, cur, 1u);
    }
    if (it.shards_seen == 0u) {
        (void)stfs_meta_object_free(ctx, map_blk, 1u);   /* 链首位置由文件头给出 ⇒ 可安全释放 */
    }
}

/**
 * ★ P0（2026-11-12 维护者 实测）：**删除回收要交还整个文件占的簇**，不只是对象头。
 *
 * 背景（实测证据 verify/evidence/r1-reclaim-2026-11-12.txt）：删除一个 64 KiB 文件后，
 * 回收站清扫只还了 **1 簇**（对象头），而该文件实际占 18 簇；主体行随即被置零
 * ⇒ 文件映射与数据簇**再无指针可达**，永久泄漏；同时 alloc_walk 少报 18 簇
 * （incomplete == 0 / skipped_ranges == 0 ⇒ 消费侧毫无信号），
 * 那些簇会被分配器当**空闲**发出去 = 不可恢复覆盖。
 *
 * 本函数是那条归还的**唯一**入口：对象头 → 文件头 → 映射分片链 → 各片数据游程，
 * 全部经 stfs_meta_object_release_deleted()（B10 脚印/冷却通道）；
 * 链遍历走**单一推导点** file_map_iter_next（不另写一套链遍历）。
 *
 * 口径（宁可泄漏，绝不瞎猜 —— 与 file_map_chain_release 逐条一致）：
 *   · 文件头读不出 / 不是文件体裁 ⇒ **只**交还对象头，返回实际交还数；
 *   · PACK 档（B2 小文件合并：簇与别的成员共享）⇒ **不在此交还**（回收必须走 B10 的
 *     pack 面，见 API 的 STFS_ALLOC_FLAG_PACK_SHARED），只交还对象头；
 *   · 某片读不出 ⇒ 到此为止，已读出的如实交还，其后的片原样留下；
 *   · 首片就读不出 ⇒ 只交还链首（它的位置由文件头给出，不是猜的）。
 *
 * 顺序纪律：对象头**最后**交还 —— 它必须活到它描述的簇都交还完。
 *
 * @return 实际交给释放通道的簇数（rc == OK 的段才计入；「没冷透 ⇒ 进 DELAYED」也算
 *         交还成功，因为它已经离开了「本主体占用」）。
 */
uint64_t stfs_meta_object_release_all_deleted(stfs_handle_t volume, stfs_cluster_t obj_cluster,
                                              uint32_t obj_clusters, uint64_t file_id)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_object_head_t oh;
    stfs_meta_file_head_t fh;
    const uint8_t *pl = NULL;
    uint64_t released = 0u;
    stfs_status_t rc;

    if (ctx == NULL || obj_cluster == 0u || obj_clusters == 0u) {
        return 0u;
    }
    memset(&oh, 0, sizeof(oh));
    memset(&fh, 0, sizeof(fh));
    rc = stfs_meta_object_load(ctx, obj_cluster, obj_clusters, 0u, &oh, &pl);
    if (rc == STFS_OK) {
        rc = stfs_meta_filehead_validate(pl, oh.payload_len, &fh);
        if (rc != STFS_OK) {
            /* 与 ledger.c 同口径：载荷长度与「头 + 内联数据」差一个头长（卷上格式的既有口径）。 */
            rc = stfs_meta_filehead_validate(pl,
                                             (uint32_t)((uint64_t)oh.payload_len +
                                                        (uint64_t)STFS_META_FILEHEAD_BYTES),
                                             &fh);
        }
    }
    if (rc == STFS_OK && fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK &&
        fh.map_blk != 0u) {
        file_map_iter_t it;
        file_map_shard_t *sh;
        uint32_t has = 0u;
        uint32_t mark = ctx->work_used;

        /* ★ P1（维护者 2026-11-12，单独成批·第 1 个）：片表 ~1540 B 不占栈（改前帧 2184 B），
         *   放 40 工作区。**顺序**：先拿外层片表，再进循环 —— `file_map_iter_next` 内部还会
         *   按 LIFO 申请自己的读缓冲，内层 reset 只回到它自己的 mark，不会踩掉外层这块。
         *   工作区不够 ⇒ 如实返回**已释放的簇数**（少报方向，安全），绝不退回栈上大数组。 */
        sh = (file_map_shard_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*sh));
        if (sh == NULL) {
            return released;
        }
        file_map_iter_init(&it, ctx, fh.map_blk, (uint64_t)fh.block_count);
        for (;;) {
            stfs_cluster_t cur = it.next_blk;
            uint32_t i;

            rc = file_map_iter_next(&it, sh, &has);
            if (rc != STFS_OK || has == 0u) {
                break;
            }
            for (i = 0u; i < sh->n; i++) {
                uint32_t got = 0u;

                if (stfs_meta_object_release_deleted(ctx, sh->first[i], sh->len[i], file_id,
                                                     &got) == STFS_OK) {
                    released += (uint64_t)sh->len[i];
                }
            }
            {
                uint32_t got = 0u;

                if (stfs_meta_object_release_deleted(ctx, cur, 1u, file_id, &got) == STFS_OK) {
                    released += 1u;
                }
            }
        }
        if (it.shards_seen == 0u) {
            uint32_t got = 0u;

            if (stfs_meta_object_release_deleted(ctx, fh.map_blk, 1u, file_id, &got) == STFS_OK) {
                released += 1u;
            }
        }
        ctx->work_used = mark;                /* 出口复位（本函数无早退，只有这一处 + 上面 NULL 分支） */
    }
    {
        uint32_t got = 0u;

        if (stfs_meta_object_release_deleted(ctx, obj_cluster, obj_clusters, file_id, &got) ==
            STFS_OK) {
            released += (uint64_t)obj_clusters;
        }
    }
    return released;
}

/**
 * ★ T12：释放一个 **v2 位置映射所描述的旧版本**（v2 旧版本回收的**唯一**入口）。
 *
 * ★ B1（段表链化）：映射现在是**分片链** ⇒ "释放映射" = 释放**整链的每一个片块** + 各片描述的
 *   全部数据簇；遍历走单一推导点（`file_map_chain_release` → `file_map_iter_next`），本函数
 *   不另写一套链遍历 ✓。`block_count` = 文件头的权威块数（判据 E/F 的右值/上界）。
 *
 * 为什么不能用 `file_chain_release`：v2 块头**没有 next**（T12 物理删除）⇒ 顺链走只能释放首簇，
 * 其余全成泄漏 ✗。映射是 v2 块序的**唯一**权威（P1）⇒ 按映射的段表释放，才对得上"这些簇归谁"。
 *
 * 顺序纪律：**先释放数据簇、最后释放映射块自己**（70 §7.2 "指针更新先于旧块释放"）—— 逐片执行
 * （见 `file_map_chain_release`）✓。
 * 映射读不出来 ⇒ **只**释放**链首**（它的位置由文件头给出），其余如实留下（宁可泄漏 ✗也**绝不**
 * 瞎猜簇号去释放 —— 猜错的代价是损坏别的文件；与 `file_chain_release` 遇到读不出的块头就停手
 * 同一取向 ✓）。
 */
static void file_map_release(stfs_meta_context_t *ctx, stfs_cluster_t map_blk, uint64_t block_count)
{
    file_map_chain_release(ctx, map_blk, block_count, 1u);
}

/* ==========================================================================
 * ★ B2（小文件合并）· 步骤 3b-ii-b：**收纳执行器**（提案 §16.2「两相收纳」的唯一实现）
 *
 * 为什么放在这里（而不是 pack 层那一段）：本函数要用 `file_reader_*`（成员数据的**唯一**读取面）
 *   与 `file_map_release()`（旧版本回收的**唯一**入口），而这两个静态实体都定义在本文件的后段
 *   ⇒ 收纳器放在它们之后，就不必为它们再开一组前向声明（少一处可漂移的声明）。
 *
 * 语义（两相的**顺序**本身就是判据）：
 *   · 相 A（**一次**）：枚举合格成员 → 组装整包镜像 → 申请 32 连续簇 → **一次**整对象写。
 *     此前 pack 尚无**任何成员引用**它 ⇒ 失败可**直释放**（与 `stfs_meta_pack_create()` 同纪律）。
 *   · 相 B（**每个成员一个事务**）：目录块（属性记录 `alloc_bytes = 0`）+ 成员档
 *     （`map_version = 2`、`first_blk` = pack 首簇、`map_blk` = 0、`block_count` = 行 `blocks`），
 *     **提交成功之后**才释放该成员旧的映射链与旧数据簇。
 *
 * 为什么相 B 只能"一个成员一个事务"：`STFS_META_TXN_SLOTS = 2u`（冻结值）—— 一次换版恰好用满
 *   两个用户槽（目录块 + 成员档）⇒ "M 个成员一次事务"在 v1 **不可能**；`M >= 2` 是**每个 pack
 *   的容量判据**（`stfs_meta_pack_image_build()` 里那条），不是每事务成员数。
 *
 * 失败口径（宁可留痕，绝不瞎猜）：
 *   · 相 A 之前/之中任何失败 ⇒ **零盘上副作用**（镜像未落盘、已申请的簇已归还）；
 *   · 相 B 中途失败 ⇒ **绝不回收 pack**（已提交的成员已指向它 —— 回收 = 数据丢失），
 *     未换版的成员原样留着（它们的旧数据簇一个都没释放）；pack 里属于它们的行只是**空间浪费**，
 *     不是错误数据（行只有在该成员真的指向 pack 时才被读侧使用）。
 *   · 成员世代/尺寸在"枚举 → 换版"之间变了 ⇒ `TXN_CONFLICT`（如实报冲突，绝不装上旧内容）。
 *
 * 零持久游标（§15.3）：槽区游标 `next_off` 与"上次收到哪"都**只在本次调用的内存里**推进，
 *   盘上没有任何"收纳到哪了"的状态；每次调用都从块链块 0 重新枚举 ⇒ 断在哪都不需要恢复流程。
 *
 * 成员数据的读取面：**只用** `file_reader_init/avail/read`（块序的唯一解释点）——收纳器不自己
 *   算"文件偏移 → 块"（那会让折算漂移出第二个实现）。
 * ========================================================================== */

/** 单包成员数的**编译期上界**（冻结几何：4 KiB 簇 = 载荷 4088 ⇒ `ROW_CAP(4096) = 82`）。 */
#define FILE_PACK_ABSORB_MAX STFS_META_PACK_ROW_CAP(4096u)
STFS_STATIC_ASSERT((uint32_t)FILE_PACK_ABSORB_MAX == 82u,
                   "4 KiB 簇的 pack 行容量必须为 82（B2 定稿几何；改了就必须重做本步的容量判据）");

/** 成员数据的填充上下文（组装器的回调只拿到"主体"，世代与长度要从候选表回查）。 */
typedef struct file_pack_fill_ctx {
    stfs_handle_t              volume;
    const stfs_meta_pack_in_t *cands;
    uint32_t                   n;
} file_pack_fill_ctx_t;

/** 受影响主体集合里是否有这一个（提交回报的**交叉校验**用；不比世代 —— 它本来就该变了）。 */
static uint32_t file_pack_acc_has(const stfs_subject_t *set, uint32_t n, const stfs_subject_t *s)
{
    uint32_t i;

    for (i = 0u; i < n; i++) {
        if (set[i].kind == s->kind && set[i].a == s->a && set[i].b == s->b) {
            return 1u;
        }
    }
    return 0u;
}

/**
 * 成员数据的填充回调：把该成员的**整份内容**（恰好 `data_len` 字节）按块边界分片搬进 `dst`。
 *
 * 四项跨校验（**必须有牙**，否则装进包里的可能是"上一次的内容"）：
 *   · 回调收到的主体必须在候选表里（组装器不得凭空发明成员）；
 *   · 长度必须与候选一致（同一来源：属性记录的 `size_bytes`）；
 *   · 成员对象的世代必须与枚举时**逐位相同**（变了 ⇒ `TXN_CONFLICT`）；
 *   · 成员档必须仍是"独立映射的数据档"（`file_head_is_v2()` 且 `block_kind == 1`）。
 * 读不满 `data_len`（映射短于属性尺寸）⇒ `CORRUPT`（如实红，**不补零凑数**）。
 */
typedef struct file_pack_fill_member_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
    file_reader_t rd;
} file_pack_fill_member_work_t;

static stfs_status_t file_pack_fill_member_impl(void *user, const stfs_subject_t *subject,
                                           uint32_t data_len, uint8_t *dst, file_pack_fill_member_work_t *ws);

static stfs_status_t file_pack_fill_member(void *user, const stfs_subject_t *subject,
                                           uint32_t data_len, uint8_t *dst)
{
    stfs_meta_context_t *work_ctx;
    file_pack_fill_member_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    if (user == NULL) return STFS_ERR_INVALID_ARG;
    work_ctx = stfs_meta_ctx_of(((file_pack_fill_ctx_t *)user)->volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_pack_fill_member_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_pack_fill_member_impl(user, subject, data_len, dst, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_pack_fill_member_impl(void *user, const stfs_subject_t *subject,
                                           uint32_t data_len, uint8_t *dst, file_pack_fill_member_work_t *ws)
{
    file_pack_fill_ctx_t *fc = (file_pack_fill_ctx_t *)user;
    stfs_meta_context_t  *ctx;

    stfs_meta_file_head_t fh;

    uint64_t              foff = 0u;
    uint32_t              got = 0u, i;
    stfs_gen_t            gen = 0u;
    stfs_status_t         rc;

    if (fc == NULL || subject == NULL || dst == NULL || data_len == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx = stfs_meta_ctx_of(fc->volume);
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    for (i = 0u; i < fc->n; i++) {
        if (fc->cands[i].subject.a == subject->a && fc->cands[i].subject.b == subject->b) {
            break;
        }
    }
    if (i >= fc->n || data_len != fc->cands[i].data_len) {
        STFS_RET_CORRUPT();      /* 组装器与收纳器已不一致（不是"少读几个字节"的小事） */
    }
    (void)memset(ws->fbuf, 0, sizeof(ws->fbuf));
    rc = stfs_meta_subject_read(fc->volume, subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, &gen);
    if (rc != STFS_OK) {
        return rc;
    }
    if ((uint32_t)gen != fc->cands[i].gen) {
        return STFS_ERR_TXN_CONFLICT; /* 世代变了 ⇒ 成员已被换过版（绝不装一份旧内容进包） */
    }
    rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
    if (rc != STFS_OK) {
        return rc;
    }
    if (file_head_is_v2(&fh) == 0u || fh.block_kind != 1u) {
        STFS_RET_CORRUPT();      /* 枚举时是 v2 数据档 ⇒ 这里必须仍是（否则会丢内容） */
    }
    rc = file_reader_init(ctx, ws->fbuf, got, &fh, &ws->rd);
    if (rc != STFS_OK) {
        return rc;
    }
    while (foff < (uint64_t)data_len) {
        uint64_t avail = 0u;
        uint64_t want = (uint64_t)data_len - foff;
        uint32_t take;

        rc = file_reader_avail(&ws->rd, foff, &avail);
        if (rc != STFS_OK) {
            return rc;
        }
        if (avail == 0u) {
            STFS_RET_CORRUPT();  /* 链/映射已无字节却还差 ⇒ 尺寸与映射自相矛盾 */
        }
        take = (uint32_t)((want > avail) ? avail : want);
        rc = file_reader_read(&ws->rd, foff, take, dst + (size_t)foff);
        if (rc != STFS_OK) {
            return rc;
        }
        foff += (uint64_t)take;
    }
    return STFS_OK;
}

/**
 * ★ **收纳执行器**（B2 步骤 3b-ii-b）。定义性说明见本段开头的段落注释与 `meta.h` 的声明处。
 *
 * 三处"顺序即判据"的落实：
 *   ① **先组装后落盘**：镜像由 `stfs_meta_pack_image_build()` 造，**落盘前先让 pack 判据自己核一遍**
 *      （`stfs_meta_pack_object_check()`）—— 判据有牙，才不会把坏包写下去；
 *   ② **先申请、后写**：簇申请失败 ⇒ 一个字节都没写；写失败 ⇒ 直释放（此刻无人引用它）；
 *   ③ **先提交、后回收**：旧映射链/旧数据簇只在成员换版**提交成功之后**释放。
 */
typedef struct stfs_meta_pack_absorb_work {
    stfs_meta_pack_in_t cands[FILE_PACK_ABSORB_MAX];
    stfs_meta_pack_row_t rows[FILE_PACK_ABSORB_MAX];
    uint32_t cand_slot[FILE_PACK_ABSORB_MAX];
    uint8_t cbuf[STFS_META_DIR_CAP_BYTES];
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
} stfs_meta_pack_absorb_work_t;

static stfs_status_t stfs_meta_pack_absorb_impl(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                    uint8_t *image, uint32_t image_bytes,
                                    uint32_t max_members, uint32_t *out_members, stfs_meta_pack_absorb_work_t *ws);

stfs_status_t stfs_meta_pack_absorb(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                    uint8_t *image, uint32_t image_bytes,
                                    uint32_t max_members, uint32_t *out_members)
{
    stfs_meta_context_t *work_ctx;
    stfs_meta_pack_absorb_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (stfs_meta_pack_absorb_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_pack_absorb_impl(volume, dir_subject, image, image_bytes, max_members, out_members, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t stfs_meta_pack_absorb_impl(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                    uint8_t *image, uint32_t image_bytes,
                                    uint32_t max_members, uint32_t *out_members, stfs_meta_pack_absorb_work_t *ws)
{
    stfs_meta_context_t  *ctx = stfs_meta_ctx_of(volume);





    file_pack_fill_ctx_t  fc;
    stfs_subject_t        acc[4];
    stfs_seq_t            seq = 0u;
    stfs_cluster_t        pack_first = 0u;
    uint64_t              space, next_off, sanity;
    uint32_t              count = 0u, n_fit = 0u, rows_n = 0u, i;
    uint32_t              chunk = 0u, chunks = 0u;
    stfs_status_t         rc;

    if (out_members != NULL) {
        *out_members = 0u;             /* 失败路径也归 0：调用方绝不会读到上一次的残值 */
    }
    if (ctx == NULL || dir_subject == NULL || out_members == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (dir_subject->kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG) {
        return STFS_ERR_INVALID_ARG;   /* 枚举面是**目录**（成员来自目录条目）⇒ 别的 kind 必拒 */
    }
    if (image == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    space = STFS_META_PACK_SPACE_BYTES(ctx->payload_bytes);
    if ((uint64_t)image_bytes < space) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (STFS_META_PACK_ROW_CAP(ctx->payload_bytes) > (uint32_t)FILE_PACK_ABSORB_MAX) {
        return STFS_ERR_NOT_SUPPORTED;  /* 几何大于 4 KiB 簇 ⇒ 本步未实现：如实拒，绝不硬装 */
    }
    if (STFS_META_PACK_ROW_CAP(ctx->payload_bytes) < 2u) {
        return STFS_ERR_NOT_SUPPORTED;  /* 装不下两行 ⇒ "M >= 2" 无从成立（也不该有 pack） */
    }

    /* ---- 相 A 之前：枚举合格成员（沿块链走完整条链）-------------------------------- */
    sanity = (uint64_t)ctx->storage.cluster_count;
    if (sanity == 0u) {
        sanity = (uint64_t)0xFFFFFFFFu;  /* 容量未知 ⇒ 退回簇号位宽（同 `dir_chain_manifest`） */
    }
    for (;;) {
        stfs_meta_dir_head_t  dh;
        stfs_meta_dirview_t   dv;
        stfs_subject_t        chunk_subj;
        uint32_t              gotc = 0u, cur = 0u, full = 0u;

        if ((uint64_t)chunks >= sanity) {
            STFS_RET_CORRUPT();   /* 链超防呆上限 ⇒ 拒（同目录层的口径，绝不无限转） */
        }
        chunks += 1u;
        rc = stfs_meta_dir_load_chunk(volume, dir_subject, chunk, ws->cbuf, &dh, &chunk_subj, &gotc);
        if (rc != STFS_OK) {
            return rc;
        }
        (void)chunk_subj;
        (void)gotc;                    /* 枚举面不需要块主体/载荷长度（换版时才要） */
        rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ws->cbuf), dh.entry_bytes,
                                    dh.entry_cap);
        if (rc != STFS_OK) {
            return rc;
        }
        for (;;) {
            stfs_meta_dirent_t    e;
            stfs_file_attrs_t     at;
            stfs_meta_file_head_t fh;
            stfs_gen_t            gen = 0u;
            uint32_t              gotf = 0u, j;

            if (count >= (uint32_t)FILE_PACK_ABSORB_MAX) {
                full = 1u;            /* 候选缓冲满：本轮到此为止（剩下的下次调用接着收） */
                break;
            }
            rc = stfs_meta_dirview_next(&dv, &cur, &e);
            if (rc == STFS_ERR_NOT_FOUND) {
                break;                /* 本块条目看完（墓碑/空洞已被遍历器跳过） */
            }
            if (rc != STFS_OK) {
                return rc;            /* 坏条目 ⇒ 如实红（不"能读多少算多少"） */
            }
            if ((e.flags & (uint32_t)STFS_META_DIRENT_FLAG_DIR) != 0u ||
                e.subject.kind != (uint32_t)STFS_SUBJECT_FILE) {
                continue;             /* 子目录 / 非文件主体都不是候选 */
            }
            for (j = 0u; j < count; j++) {
                if (ws->cands[j].subject.a == e.subject.a && ws->cands[j].subject.b == e.subject.b) {
                    break;
                }
            }
            if (j < count) {
                continue;             /* 同一主体在同一目录里出现两次：只收一次（一次换版两条目同指） */
            }
            /* 属性记录是"逻辑尺寸"的**唯一**来源；空槽 ⇒ 该条目不是候选（目录层的判据面） */
            (void)memset(&at, 0, sizeof(at));
            at.struct_size = (uint32_t)sizeof(at);
            if (stfs_meta_attrs_area_get(ws->cbuf + dh.attrs_off, dh.attrs_cap, e.attrs_slot, &at) !=
                STFS_OK) {
                continue;
            }
            if (at.size_bytes <= (uint64_t)STFS_META_FILE_PAYLOAD_DATA_BYTES) {
                continue;             /* 内联档不打包（**已冻结**的裁定） */
            }
            if (at.size_bytes > (uint64_t)0xFFFFFFFFu) {
                continue;             /* 尺寸超出 u32 面 ⇒ 绝不可能进 128 KiB 的包（先防截断） */
            }
            if (stfs_meta_pack_eligible(ctx->payload_bytes, (uint32_t)at.size_bytes) == 0u) {
                continue;             /* 超半包 / 内联 ⇒ 3a 的唯一资格判据说了不算 */
            }
            /* 成员档：世代（行 `gen` 的唯一来源）与"是否独立映射的数据档"都要它回答 */
            (void)memset(ws->fbuf, 0, sizeof(ws->fbuf));
            rc = stfs_meta_subject_read(volume, &e.subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &gotf,
                                        &gen);
            if (rc == STFS_ERR_SUBJECT_UNKNOWN || rc == STFS_ERR_NOT_FOUND) {
                continue;             /* 条目指向的主体/对象不在 ⇒ 不是候选（不替目录层判坏） */
            }
            if (rc != STFS_OK) {
                return rc;
            }
            rc = stfs_meta_filehead_validate(ws->fbuf, gotf, &fh);
            if (rc != STFS_OK) {
                return rc;            /* 头坏 ⇒ 如实红（**不**跳过损坏） */
            }
            if (file_head_is_v2(&fh) == 0u || fh.block_kind != 1u) {
                continue;             /* 已是成员档 / 内联档 / 空档 ⇒ 无可收 */
            }
            ws->cands[count].subject = e.subject;
            ws->cands[count].gen = (uint32_t)gen;
            ws->cands[count].data_len = (uint32_t)at.size_bytes;
            ws->cand_slot[count] = e.attrs_slot;
            count += 1u;
        }
        if (full != 0u || dh.reserved0 == 0u) {
            break;
        }
        if (dh.reserved0 <= chunk) {
            STFS_RET_CORRUPT();   /* 链指针必须严格递增（防环；同目录层口径） */
        }
        chunk = dh.reserved0;
    }
    if (count < 2u) {
        return STFS_OK;                /* 候选不足两个 ⇒ 组不出 M >= 2 的包（正常结果） */
    }

    /* ---- 相 A 之一：选出能装进一个包的**最长前缀**（绝不裁成员、绝不截断、绝不搬家）---- */
    next_off = (uint64_t)ctx->payload_bytes;   /* 槽区自第 1 簇起（第 0 簇 = 成员表） */
    for (i = 0u; i < count; i++) {
        stfs_meta_pack_row_t r;
        uint64_t              nn = 0u;

        if (max_members != 0u && n_fit >= max_members) {
            break;
        }
        rc = stfs_meta_pack_slot_place(ctx->payload_bytes, next_off, ws->cands[i].data_len, 0u, &r,
                                       &nn);
        if (rc == STFS_ERR_NO_SPACE) {
            break;                     /* 这一位放不下 ⇒ 到此为止（已选的照收，剩下的下次再收） */
        }
        if (rc != STFS_OK) {
            return rc;
        }
        next_off = nn;
        n_fit += 1u;
    }
    if (n_fit < 2u) {
        return STFS_OK;                /* 装得下的不足两个 ⇒ `M >= 2` 不成立 ⇒ 不组包 */
    }

    /* ---- 相 A 之二：组装镜像 → 判据自核 → 申请 32 连续簇 → 一次整对象写 -------------- */
    fc.volume = volume;
    fc.cands = ws->cands;
    fc.n = n_fit;
    rc = stfs_meta_pack_image_build(ctx->payload_bytes, ws->cands, n_fit, file_pack_fill_member, &fc,
                                    image, image_bytes, ws->rows, (uint32_t)FILE_PACK_ABSORB_MAX,
                                    &rows_n);
    if (rc != STFS_OK) {
        return rc;                     /* 一个字节都没落盘（镜像与出参由调用方整份丢弃） */
    }
    if (rows_n != n_fit) {
        STFS_RET_CORRUPT();       /* 组装器回报的行数与输入不符 ⇒ 两遍已漂移 */
    }
    {
        stfs_meta_object_head_t oh;

        (void)memcpy(&oh, image, sizeof(oh));   /* 对齐安全：判据按结构体读对象头 */
        rc = stfs_meta_pack_object_check(&oh, image, (uint32_t)space, ctx->payload_bytes, NULL);
        if (rc != STFS_OK) {
            return rc;                 /* 组装结果过不了 pack 判据 ⇒ 绝不落盘 */
        }
    }
    rc = stfs_meta_alloc_clusters(ctx, (uint32_t)STFS_META_PACK_CLUSTERS,
                                  (uint32_t)STFS_ST_PURPOSE_NORMAL, &pack_first);
    if (rc != STFS_OK) {
        return rc;                     /* 没拿到簇 ⇒ 盘上零副作用 */
    }
    rc = stfs_meta_object_write_prepared(ctx, pack_first, (uint32_t)STFS_META_PACK_CLUSTERS, image);
    if (rc != STFS_OK) {
        (void)stfs_meta_object_free(ctx, pack_first, (uint32_t)STFS_META_PACK_CLUSTERS);
        return rc;                     /* 尚无成员引用它 ⇒ 直释放（同 pack_create 的纪律） */
    }

    /* ---- 相 B：**每个成员一个事务**（目录块 + 成员档恰好用满两个用户槽）-------------- */
    for (i = 0u; i < n_fit; i++) {
        stfs_meta_dir_head_t  dh;
        stfs_subject_t        chunk_subj;
        stfs_file_attrs_t     at;
        stfs_meta_file_head_t fh;
        stfs_gen_t            gen = 0u;
        stfs_txn_id_t         txn = 0u;
        uint32_t              ci = 0u, gotc = 0u, gotf = 0u;

        /* ① 该条目在**哪一块**：属性槽只在块内唯一 ⇒ 必须 (主体, 属性槽) 两键定位 */
        rc = stfs_meta_dir_find_chunk_of_entry(volume, dir_subject, &ws->cands[i].subject,
                                               ws->cand_slot[i], &ci, ws->cbuf);
        if (rc != STFS_OK) {
            return rc;                 /* 找不到 ⇒ 如实红（**不**回收 pack：可能已有成员指向它） */
        }
        rc = stfs_meta_dir_load_chunk(volume, dir_subject, ci, ws->cbuf, &dh, &chunk_subj, &gotc);
        if (rc != STFS_OK) {
            return rc;
        }
        (void)memset(&at, 0, sizeof(at));
        at.struct_size = (uint32_t)sizeof(at);
        rc = stfs_meta_attrs_area_get(ws->cbuf + dh.attrs_off, dh.attrs_cap, ws->cand_slot[i], &at);
        if (rc != STFS_OK) {
            return rc;
        }
        if (at.size_bytes != (uint64_t)ws->cands[i].data_len) {
            return STFS_ERR_TXN_CONFLICT;   /* 尺寸在"枚举 → 换版"之间变了 ⇒ 包里的行会与它不符 */
        }
        /* ② 成员档**现读**：世代必须仍是枚举时那个；换版要用的旧块数也取自它 */
        (void)memset(ws->fbuf, 0, sizeof(ws->fbuf));
        rc = stfs_meta_subject_read(volume, &ws->cands[i].subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &gotf,
                                    &gen);
        if (rc != STFS_OK) {
            return rc;
        }
        if ((uint32_t)gen != ws->cands[i].gen) {
            return STFS_ERR_TXN_CONFLICT;
        }
        rc = stfs_meta_filehead_validate(ws->fbuf, gotf, &fh);
        if (rc != STFS_OK) {
            return rc;
        }
        if (file_head_is_v2(&fh) == 0u || fh.block_kind != 1u) {
            STFS_RET_CORRUPT();   /* 枚举时是 v2 数据档 ⇒ 这里必须仍是（否则换版会丢内容） */
        }
        /* ③ 属性记录：成员的数据此后由 pack 承载 ⇒ 不再占独立簇（§16.3 的记账口径） */
        at.alloc_bytes = 0u;
        rc = stfs_meta_attrs_area_put(ws->cbuf + dh.attrs_off, dh.attrs_cap, ws->cand_slot[i], &at);
        if (rc != STFS_OK) {
            return rc;
        }
        /* ④ 成员档换版：`first_blk` = pack 首簇、`map_blk` = 0、`block_count` = 行 `blocks` */
        filehead_put_fields(ws->fbuf, fh.flags, 1u, pack_first, ws->rows[i].blocks);
        file_wr_u32(ws->fbuf + STFS_META_FILE_OFF_MAP_VERSION,
                    (uint32_t)STFS_META_FILE_MAP_VERSION_PACK);
        file_wr_u64(ws->fbuf + STFS_META_FILE_OFF_MAP_BLK, 0u);
        /* ⑤ 一次事务换"目录块 + 成员档"两个主体（用户槽恰好两个 ⇒ 这就是上限） */
        rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_stage_write(volume, &chunk_subj,
                                           (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                           (uint64_t)chunk_subj.a, 0u, 0u, ws->cbuf, gotc);
        }
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_stage_write(volume, &ws->cands[i].subject,
                                           (uint32_t)STFS_META_OBJ_FILE,
                                           (uint64_t)ws->cands[i].subject.a, 0u, 0u, ws->fbuf, gotf);
        }
        if (rc == STFS_OK) {
            uint32_t ac = (uint32_t)(sizeof(acc) / sizeof(acc[0]));

            rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
            if (rc == STFS_OK &&
                (ac != 2u || file_pack_acc_has(acc, ac, &chunk_subj) == 0u ||
                 file_pack_acc_has(acc, ac, &ws->cands[i].subject) == 0u)) {
                rc = STFS_ERR_CORRUPT;  /* 提交回报的主体不是我以为的那两个 ⇒ 立刻红 */
            }
        }
        if (rc != STFS_OK) {
            (void)stfs_meta_txn_abort(volume, txn);
            return rc;      /* **不**回收 pack：已提交的成员已指向它（回收 = 数据丢失） */
        }
        /* ⑥ 提交成功**之后**才释放旧的映射链 + 旧数据簇（"指针更新先于旧块释放"） */
        file_map_release(ctx, fh.map_blk, (uint64_t)fh.block_count);
    }
    *out_members = n_fit;
    return STFS_OK;
}
/**
 * v2：**以映射为权威**校验文件的块序。
 *
 * ★ T12（把 T6 的"不读 next"落成"没有 next"）：**v2 块头里没有 `next` 字段**（物理删除 ✓），
 *   因此这里**没有**"链与映射交叉校验"这一条 —— 不是"放松判据"，而是那条判据的对象不存在了：
 *   · v1：`next` 是位置的**第二份表述** ⇒ 交叉校验有意义（`file_chain_validate` 判据⑤/⑥）；
 *   · v2：位置的**唯一**表述就是映射本身（P1）⇒ 交叉校验无处可校；
 *   · 顶上来的新判据：**块头自校验 CRC32C**（`file_blockhead_get` 的 v2 分支，
 *     覆盖 `[used][flags][reserved]`）+ 头/映射/`block_count` 三者互洽 ⇒ 判据只增不减 ✓。
 *   附带效果（T6 的崩溃窗口**从此不是窗口**）：追加快路就地改写的只有末块的 `used`，
 *   而"旧头 + 旧映射"对旧尺寸的读只用到 `used ≤ cap` 与 Σused ≥ 旧 size ⇒ 旧视图永远自洽 ✓。
 * 其余判据逐条与 v1 各自成立的部分**相同**（牙齿不丢）：
 *   ① `first[0]` 必须等于头里的 `first_blk`；段长之和必须等于 `block_count`；
 *   ② 每段必须与上一段**物理不紧邻**（映射按邻接合并 ⇒ 合并后的段表不允许再出现"可并"的相邻段）；
 *   ③ 每块簇号在本卷数据区内；`check_alloc != 0` 时**还要求**宿主能查且确实已分配
 *      （数据读路径用；`extents` 结构度量**不查** —— 见下）；
 *   ④ `used <= cap`；非末块 `used == cap`；
 *   ⑤ `used` 之和 ≥ `size`（禁止静默截断）。`size == 0` 表示"只校验结构"（`extents` 度量用）。
 *
 * 为什么把"分配状态检查"做成开关（`check_alloc`）——**这是被一次真回归逼出来的**：
 *   `extents` 从 v1 起就是**结构度量**（v1 那条路只查指针域内与块头，从不查分配状态），
 *   而宿主的 `query_states` 是**可选**回调：宿主可以合法地"只读挂载且还没把状态表填起来"
 *   （本仓 `tools/stfs_use` 的 `extents` 路径就是直接只读挂载、没有 seed 位图）——
 *   此时回调会把**在用簇**报成 FREE（宿主撒了谎 / 没准备好），若结构度量据此判 CORRUPT，
 *   就会出现"stat/getfile 全对、只有 extents 红"的假坏（实测 17e5ae8 上正是如此）。
 *   于是：**结构度量只看结构**（`check_alloc = 0`，与 v1 对齐），
 *   **数据读路径才查分配状态**（`check_alloc = 1`，与 v1 `file_chain_validate` 判据② 对齐）
 *   —— 同一个面在 v1/v2 上做同一类检查，这才是"两布局语义一致"。
 */
/**
 * ★ 批 1-①：把一次读请求折算成**块范围** [b0, b1)（校验与装载共用的唯一比例实现）。
 *
 * 语义：覆盖本次读写涉及的全部块（ceil 上取整），再套**最小比例** MIN_BLOCKS（向两侧扩，撞边就停）。
 * 为什么向两侧扩：读到的块之前后相邻的块头/CRC 是同一批元数据，扩到下限能保住「小读也不是零验证」。
 * 纯计算：不读盘、不改状态。
 */
static void file_map_range_of(uint32_t cap, uint64_t block_count, uint64_t off, uint64_t len,
                              uint32_t min_blocks, uint64_t *out_b0, uint64_t *out_b1)
{
    uint64_t b0;
    uint64_t b1;
    uint64_t need;
    uint64_t minb = (uint64_t)((min_blocks != 0u) ? min_blocks : FILE_MAP_RANGE_MIN_BLOCKS);

    if (out_b0 == NULL || out_b1 == NULL) { return; }
    *out_b0 = 0u;
    *out_b1 = 0u;
    if (cap == 0u || block_count == 0u) { return; }
    b0 = off / (uint64_t)cap;
    if (b0 >= block_count) { b0 = block_count - 1u; }
    if (len == 0u) { b1 = b0 + 1u; }
    else { b1 = (off + len + (uint64_t)cap - 1u) / (uint64_t)cap; }
    if (b1 <= b0) { b1 = b0 + 1u; }
    if (b1 > block_count) { b1 = block_count; }
    need = ((b1 - b0) * FILE_MAP_RANGE_K_NUM + FILE_MAP_RANGE_K_DEN - 1u) / FILE_MAP_RANGE_K_DEN;
    if (need < minb) { need = minb; }
    if (need > block_count) { need = block_count; }
    if (need > (b1 - b0)) {
        uint64_t extra = need - (b1 - b0);
        uint64_t back = extra / 2u;

        if (back > b0) { back = b0; }
        b0 -= back;
        b1 += extra - back;
        if (b1 > block_count) { b1 = block_count; }
        if (b1 - b0 < need) { b0 = (b1 > need) ? (b1 - need) : 0u; }
    }
    if (b1 <= b0) { b1 = b0 + 1u; }
    *out_b0 = b0;
    *out_b1 = b1;
}

static stfs_status_t file_map_validate(stfs_meta_context_t *ctx,
                                       const stfs_meta_file_head_t *fh,
                                       const stfs_cluster_t *first, const uint32_t *len,
                                       uint32_t n, uint64_t size, uint32_t check_alloc)
{
    uint32_t cap = file_block_cap(ctx);
    uint32_t i;
    uint32_t k = 0u;
    uint64_t total = 0u;
    uint64_t sum = 0u;

    if (cap == 0u || fh == NULL || first == NULL || len == NULL || n == 0u) {
        STFS_RET_CORRUPT();
    }
    if (first[0] != fh->first_blk) {
        STFS_RET_CORRUPT();               /* ① 映射首段必须与头一致 */
    }
    for (i = 0u; i < n; i++) {
        if (len[i] == 0u) {
            STFS_RET_CORRUPT();
        }
        total += (uint64_t)len[i];
        if (i > 0u && first[i - 1u] + len[i - 1u] == first[i]) {
            STFS_RET_CORRUPT();           /* ② 相邻段可并 ⇒ 映射不是"按邻接合并"的形态 */
        }
    }
    if (total != (uint64_t)fh->block_count) {
        STFS_RET_CORRUPT();               /* ① 段长之和 == 链长 */
    }
    for (i = 0u; i < n; i++) {
        uint32_t j = 0u;
        uint32_t batch = 0u;

        if (ctx->io_scratch != NULL && ctx->payload_bytes != 0u) {
            batch = (uint32_t)(ctx->io_scratch_bytes / (uint32_t)ctx->payload_bytes);
            /* 批上限 = 调用方按**实测速率**给的预算（io_batch_bytes）；0 = 保守 32 簇。
             *   不再用“固定簇数 + 固定吞吐假设”（1.2-2.7MB/s 下会超 100ms）。 */
            if (ctx->io_batch_bytes != 0u && ctx->payload_bytes != 0u) {
                uint32_t by_budget = ctx->io_batch_bytes / (uint32_t)ctx->payload_bytes;
                if (by_budget < batch) { batch = by_budget; }
            } else if (batch > 32u) { batch = 32u; }
        }
        while (j < len[i]) {
            stfs_cluster_t cur = first[i] + j;
            uint32_t used = 0u;
            uint32_t is_last = (k + 1u == fh->block_count) ? 1u : 0u;
            stfs_status_t rc;
            uint32_t take = len[i] - j;

            if (take > batch) { take = batch; }
            /* ★批读（消费者就在这）：一次设备读 take 簇 + 30 层逐簇 CRC，再在内存里验块头。
             *   之前这里是“每块一次 16 B 读”，30 层为验 CRC 会加载整簇 ⇒ 16 B 读被放大成 4 KiB。 */
            if (take >= 2u && batch != 0u) {
                uint32_t t;
                int pre_ok = 1;
                stfs_st_io_result_t bio;

                for (t = 0u; t < take; t++) {
                    if (file_cluster_ok(ctx, first[i] + j + t) == 0u) { pre_ok = 0; break; }
                    if (check_alloc != 0u &&
                        file_cluster_allocated(ctx, first[i] + j + t) != STFS_OK) { pre_ok = 0; break; }
                }
                memset(&bio, 0, sizeof(bio));
                bio.struct_size = (uint32_t)sizeof(bio);
                if (pre_ok != 0 &&
                    stfs_st_read_clusters(ctx->storage_handle, first[i] + j, take,
                                          ctx->io_scratch, ctx->io_scratch_bytes,
                                          (uint32_t)STFS_VERIFY_CRC32C, &bio) == STFS_OK) {
                    for (t = 0u; t < take; t++) {
                        uint32_t u2 = 0u;
                        uint32_t last2 = ((k + 1u) == fh->block_count) ? 1u : 0u;
                        const uint8_t *bh = ctx->io_scratch + (size_t)t * (size_t)ctx->payload_bytes;

                        rc = file_blockhead_get(bh, FILE_BH_V2, NULL, &u2, NULL);
                        if (rc != STFS_OK) { return rc; }
                        if (last2 != 0u) {
                            if (sum < size) { sum += (uint64_t)u2; }
                        } else {
                            if (u2 != cap) { STFS_RET_CORRUPT(); }
                            if (sum < size) { sum += (uint64_t)u2; }
                        }
                        k += 1u;
                    }
                    j += take;
                    continue;
                }
            }
            /* 退回逐块（含取不到 staging / 区间异常的情况）：语义与旧路径一致。 */
            if (file_cluster_ok(ctx, cur) == 0u) {
                STFS_RET_CORRUPT();       /* ③ 指针越界 */
            }
            if (check_alloc != 0u) {
                rc = file_cluster_allocated(ctx, cur);
                if (rc != STFS_OK) {
                    return rc;                 /* ③ 指向未分配簇（仅数据读路径查） */
                }
            }
            /* ★ v2 布局：块序只由映射回答，**没有 next 可读**（T12）；块头自校验在 get 里 ✓ */
            rc = file_block_read_hdr(ctx, cur, FILE_BH_V2, NULL, &used, NULL);
            if (rc != STFS_OK) {
                return rc;
            }
            if (used > cap) {
                STFS_RET_CORRUPT();       /* ④ 块内长度超过容量 */
            }
            if (is_last != 0u) {
                /*
                 * ★ 末块：没有 `next` 可查（v2 无此字段 ✓），"末块"标记也不是判据（T6）；
                 *   容量贡献照常计入 Σused（判据⑤）。
                 */
                if (sum < size) {
                    sum += (uint64_t)used;
                }
            } else {
                if (used != cap) {
                    STFS_RET_CORRUPT();   /* ④ 非末块必须满 */
                }
                if (sum < size) {
                    sum += (uint64_t)used;
                }
            }
            j += 1u;
            k += 1u;
        }
    }
    if (sum < size) {
        STFS_RET_CORRUPT();               /* ⑤ 块总长不足 ⇒ 禁止静默截断 */
    }
    return STFS_OK;
}

/**
 * ★ 批 1-①：file_map_validate 的**按范围**版本（成本 ∝ 本次读涉及的块）。
 *
 * 与整图版的**唯一差别**：只对 [b0, b1) 之外的块不做设备读（那些块不在本次操作范围内），
 * 其余判据逐条照旧 —— 范围内的块**仍然**逐簇验 CRC、查分配位、验块头；映射结构判据
 * （首段与头一致 / 段长非零 / 段不可邻接合并 / Σ段长 == block_count）本来就是纯内存比较，全保留。
 *
 * 刻意不做的：Σused ≥ size（判据⑤）。那条判据的语义是「整条链的容量之和 ≥ 尺寸」，
 * 只有整图模式下才成立；range 模式改为逐块判据（非末块必须满 used == cap）。
 * 「整图校验」入口仍然保留（STFS_META_MAP_SCOPE_FULL ⇒ file_map_validate）。
 */
static stfs_status_t file_map_validate_range(stfs_meta_context_t *ctx,
                                            const stfs_meta_file_head_t *fh,
                                            const stfs_cluster_t *first, const uint32_t *len,
                                            uint32_t n, uint32_t check_alloc,
                                            uint64_t b0, uint64_t b1)
{
    uint32_t cap = file_block_cap(ctx);
    uint32_t i;
    uint64_t k = 0u;
    uint64_t total = 0u;

    if (cap == 0u || fh == NULL || first == NULL || len == NULL || n == 0u) {
        STFS_RET_CORRUPT();
    }
    if (first[0] != fh->first_blk) {
        STFS_RET_CORRUPT();               /* ① 映射首段必须与头一致 */
    }
    for (i = 0u; i < n; i++) {
        if (len[i] == 0u) {
            STFS_RET_CORRUPT();
        }
        total += (uint64_t)len[i];
        if (i > 0u && first[i - 1u] + len[i - 1u] == first[i]) {
            STFS_RET_CORRUPT();           /* ② 相邻段可并 ⇒ 映射不是「按邻接合并」的形态 */
        }
    }
    if (total != (uint64_t)fh->block_count) {
        STFS_RET_CORRUPT();               /* ① 段长之和 == 链长 */
    }
    if (b1 <= b0) { b1 = b0 + 1u; }
    if (b1 > (uint64_t)fh->block_count) { b1 = (uint64_t)fh->block_count; }
    for (i = 0u; i < n; i++) {
        uint32_t j = 0u;
        uint32_t batch = 0u;

        if (k >= b1) { break; }
        if (ctx->io_scratch != NULL && ctx->payload_bytes != 0u) {
            batch = (uint32_t)(ctx->io_scratch_bytes / (uint32_t)ctx->payload_bytes);
            if (ctx->io_batch_bytes != 0u && ctx->payload_bytes != 0u) {
                uint32_t by_budget = ctx->io_batch_bytes / (uint32_t)ctx->payload_bytes;
                if (by_budget < batch) { batch = by_budget; }
            } else if (batch > 32u) { batch = 32u; }
        }
        while (j < len[i] && k < b1) {
            stfs_cluster_t cur = first[i] + j;
            uint32_t used = 0u;
            uint32_t is_last = ((k + 1u) == (uint64_t)fh->block_count) ? 1u : 0u;
            stfs_status_t rc;
            uint32_t take = len[i] - j;

            if (k + (uint64_t)take > b1) { take = (uint32_t)(b1 - k); }
            if (k < b0) {
                uint64_t skip = b0 - k;
                if (skip >= (uint64_t)take) { j += take; k += (uint64_t)take; continue; }
                j += (uint32_t)skip;
                k += skip;
                take -= (uint32_t)skip;
                continue;                 /* 重新进入：此时 k == b0，范围外的块一次都没读 */
            }
            if (take > batch && batch != 0u) { take = batch; }
            if (take >= 2u && batch != 0u) {
                uint32_t t;
                int pre_ok = 1;
                stfs_st_io_result_t bio;

                for (t = 0u; t < take; t++) {
                    if (file_cluster_ok(ctx, first[i] + j + t) == 0u) { pre_ok = 0; break; }
                    if (check_alloc != 0u &&
                        file_cluster_allocated(ctx, first[i] + j + t) != STFS_OK) { pre_ok = 0; break; }
                }
                memset(&bio, 0, sizeof(bio));
                bio.struct_size = (uint32_t)sizeof(bio);
                if (pre_ok != 0 &&
                    stfs_st_read_clusters(ctx->storage_handle, first[i] + j, take,
                                          ctx->io_scratch, ctx->io_scratch_bytes,
                                          (uint32_t)STFS_VERIFY_CRC32C, &bio) == STFS_OK) {
                    for (t = 0u; t < take; t++) {
                        uint32_t u2 = 0u;
                        uint32_t last2 = ((k + 1u) == (uint64_t)fh->block_count) ? 1u : 0u;
                        const uint8_t *bh = ctx->io_scratch + (size_t)t * (size_t)ctx->payload_bytes;

                        rc = file_blockhead_get(bh, FILE_BH_V2, NULL, &u2, NULL);
                        if (rc != STFS_OK) { return rc; }
                        if (last2 == 0u && u2 != cap) { STFS_RET_CORRUPT(); }
                        k += 1u;
                    }
                    j += take;
                    continue;
                }
            }
            if (file_cluster_ok(ctx, cur) == 0u) {
                STFS_RET_CORRUPT();       /* ③ 指针越界 */
            }
            if (check_alloc != 0u) {
                rc = file_cluster_allocated(ctx, cur);
                if (rc != STFS_OK) {
                    return rc;                 /* ③ 指向未分配簇（仅数据读路径查） */
                }
            }
            rc = file_block_read_hdr(ctx, cur, FILE_BH_V2, NULL, &used, NULL);
            if (rc != STFS_OK) {
                return rc;
            }
            if (used > cap) {
                STFS_RET_CORRUPT();       /* ④ 块内长度超过容量 */
            }
            if (is_last == 0u && used != cap) {
                STFS_RET_CORRUPT();       /* ④ 非末块必须满 */
            }
            j += 1u;
            k += 1u;
        }
    }
    return STFS_OK;
}
typedef struct stfs_meta_file_ioctl_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
    stfs_cluster_t run_first[STFS_META_MAP_MAX_RUNS];
    uint32_t run_len[STFS_META_MAP_MAX_RUNS];
    uint8_t map_buf[STFS_META_FILE_MAP_BYTES];
    stfs_cluster_t mfirst[FILE_CHAIN_MAX_SEGS];
    uint32_t mlen[FILE_CHAIN_MAX_SEGS];
    stfs_cluster_t dec_first[STFS_META_MAP_MAX_RUNS];
    uint32_t dec_len[STFS_META_MAP_MAX_RUNS];
} stfs_meta_file_ioctl_work_t;

static stfs_status_t stfs_meta_file_ioctl_impl(stfs_handle_t volume, stfs_handle_t handle, uint32_t code,
                                   const uint8_t *in_buf, uint32_t in_len,
                                   uint8_t *out_buf, uint32_t *out_len, stfs_meta_file_ioctl_work_t *ws);

stfs_status_t stfs_meta_file_ioctl(stfs_handle_t volume, stfs_handle_t handle, uint32_t code,
                                   const uint8_t *in_buf, uint32_t in_len,
                                   uint8_t *out_buf, uint32_t *out_len)
{
    stfs_meta_context_t *work_ctx;
    stfs_meta_file_ioctl_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (stfs_meta_file_ioctl_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_file_ioctl_impl(volume, handle, code, in_buf, in_len, out_buf, out_len, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t stfs_meta_file_ioctl_impl(stfs_handle_t volume, stfs_handle_t handle, uint32_t code,
                                   const uint8_t *in_buf, uint32_t in_len,
                                   uint8_t *out_buf, uint32_t *out_len, stfs_meta_file_ioctl_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    /*
     * 载荷缓冲必须是**整个载荷上限**（不是 32 B）：载荷内布局的文件的 `payload_len`
     * 是 2048，只给 32 B 会让 `stfs_meta_subject_read` 回 `BUFFER_TOO_SMALL` ——
     * 于是"取 32 B 文件头"这个面在**任何有数据的文件**上都拿不到头（本批修）。
     */

    uint32_t got = 0u;
    stfs_gen_t gen = 0u;
    stfs_meta_file_head_t fh;
    stfs_status_t rc;

    if (ctx == NULL || out_len == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (code != STFS_META_IOCTL_FILE_HEAD && code != STFS_META_IOCTL_FILE_EXTENTS) {
        return STFS_ERR_NOT_SUPPORTED;       /* 未定义的 code ⇒ 如实不支持（不发明） */
    }
    if (in_len != 0u) {
        return STFS_ERR_INVALID_ARG;         /* 本段 code 都不接受输入 */
    }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out_buf == NULL) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    rc = stfs_meta_subject_read(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, &gen);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
    if (rc != STFS_OK) {
        return rc;
    }

    if (code == STFS_META_IOCTL_FILE_EXTENTS) {
        /*
         * 物理连续段数（只读度量，见 meta.h 的 code 注释）。
         *   · 空文件（block_kind == 0）⇒ runs = 0、block_count = 0；
         *   · 载荷内布局（first_blk == 0）⇒ runs = 1、block_count = 1（数据在对象载荷里，
         *     没有"跳簇"，物理上就是连着的一整块 ⇒ 按 1 段报，不假装 0 段）；
         *   · 独立簇块链 ⇒ 若下一块簇号 == 当前簇号 + 1 则仍在同一段，否则段数 +1。
         * 链上任何一处结构不成立 ⇒ `CORRUPT`（**不**报一个偏小的段数 —— 那会静默掩盖损坏）。
         */
        uint32_t runs = 0u;
        uint32_t count = 0u;
        /* R1 v2 groundwork: 段表（位置映射）随走链一起收集，用于编解码自检 ✓ */



        uint32_t map_runs = 0u;
        uint32_t map_cap_ok = 1u;
        uint32_t i_run;

        if (*out_len < 8u) {
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        /*
         * ★ v2（有映射）：**以映射为权威**直接给出 runs/count（P1 = 位置为权威）——
         *   段数就是映射的段数、块数就是段长之和；结构由 `file_map_validate` 逐块校验
         *   （链只作交叉校验：非末块 next 必须落到映射里的下一块）。
         *   **末块 next 不检查** ⇒ R1b 崩溃窗口内（旧末块 next 已改、新头未提交）布局查询
         *   与数据读一样必须可用 ✓。
         */
        if (file_head_is_v2(&fh) != 0u) {


            uint32_t mn = 0u;

            if (fh.block_kind != 1u) {
                STFS_RET_CORRUPT();       /* v2 却报"无数据" ⇒ 自相矛盾 */
            }
            rc = file_map_load_all(ctx, fh.map_blk, fh.block_count, ws->mfirst, ws->mlen,
                                   (uint32_t)FILE_CHAIN_MAX_SEGS, &mn);
            if (rc != STFS_OK) {
                return rc;
            }
            rc = file_map_validate(ctx, &fh, ws->mfirst, ws->mlen, mn, 0u, 0u);
            /*        ↑ size=0：只校验结构；check_alloc=0：结构度量**不查**宿主状态表（见函数头） */
            if (rc != STFS_OK) {
                return rc;
            }
            file_wr_u32(out_buf, mn);
            file_wr_u32(out_buf + 4u, fh.block_count);
            *out_len = 8u;
            (void)in_buf;
            return STFS_OK;
        }
        /*
         * 批 R1-v1退役：**旧 v1 内嵌链的度量分支已删除**（§H.2 删除优先）。
         * 独立簇文件（`first_blk != 0`）只可能走上面的位置映射分支："没有映射的独立簇"
         * 在 `stfs_meta_filehead_validate` 就被 `CORRUPT` 拒掉 ⇒ 这里不存在
         * "按 `next_blk` 再走一遍链"的第二份实现。走到这里的只可能是 `first_blk == 0`
         * 的载荷内单块（`block_kind == 0` 的空文件则 runs/count 保持 0）。
         */
        if (fh.block_kind == 1u) {
            if (fh.first_blk != 0u) {
                STFS_RET_CORRUPT();   /* 头闸门保证不可能 ⇒ 自相矛盾，拒 */
            }
            runs = 1u;
            count = 1u;
            if (map_runs < STFS_META_MAP_MAX_RUNS) {
                ws->run_first[map_runs] = 0u;  /* 载荷内布局：位置在对象里，记 0 段首 ✓ */
                ws->run_len[map_runs] = 1u;
                map_runs++;
            } else {
                map_cap_ok = 0u;
            }
        }
        /*
         * ★ R1 v2 groundwork 自检（P2 负反馈）：把段表编码成 v2 map 记录、再解码回读、
         *   逐字段比对 ⇒ 编码器/解码器本身在**每次查询**上被验证 ✓；任何不一致 ⇒ CORRUPT（fail-closed ✓）。
         *   段数超过 STFS_META_MAP_MAX_RUNS 时只做"已记录部分"的自检，并**不**影响对外的 runs/count ✓。
         */
        if (map_cap_ok != 0u) {
            uint32_t enc = file_map_encode(ws->map_buf, (uint32_t)sizeof(ws->map_buf),
                                           ws->run_first, ws->run_len, map_runs);
            uint32_t dec_n = 0u;


            uint32_t dec;

            if (enc == 0u) {
                STFS_RET_CORRUPT();
            }
            dec = file_map_decode(ws->map_buf, enc, ws->dec_first, ws->dec_len,
                                  (uint32_t)STFS_META_MAP_MAX_RUNS, &dec_n);
            if (dec != enc || dec_n != map_runs) {
                STFS_RET_CORRUPT();
            }
            for (i_run = 0u; i_run < map_runs; i_run++) {
                if (ws->dec_first[i_run] != ws->run_first[i_run] || ws->dec_len[i_run] != ws->run_len[i_run]) {
                    STFS_RET_CORRUPT();
                }
            }
            /* 段长之和必须等于块数（结构自洽 ✓） */
            {
                uint32_t sum = 0u;
                for (i_run = 0u; i_run < map_runs; i_run++) {
                    sum += ws->run_len[i_run];
                }
                if (sum != count) {
                    STFS_RET_CORRUPT();
                }
            }
        }
        /*
         * 批 R1-v1退役：v1 链分支已删除 ⇒ 能走到这里的独立簇文件**必有位置映射**
         * （`stfs_meta_filehead_validate` 已把"没有映射的独立簇"挡在 `CORRUPT`）。
         * 原先的"v2 映射与链交叉校验"在 v2 早期分支里（映射为权威 + 链交叉校验都在
         * `file_map_validate` 里），此处不再保留第二份实现 ✓。
         */
        file_wr_u32(out_buf, runs);
        file_wr_u32(out_buf + 4u, count);
        *out_len = 8u;
        (void)in_buf;
        return STFS_OK;
    }
    if (*out_len < STFS_META_FILEHEAD_BYTES) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    {
        uint32_t i;
        for (i = 0u; i < STFS_META_FILEHEAD_BYTES; i++) {
            out_buf[i] = ws->fbuf[i];
        }
    }
    *out_len = STFS_META_FILEHEAD_BYTES;
    (void)in_buf;
    return STFS_OK;
}

typedef struct stfs_meta_file_read_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
    file_reader_t rd;
    stfs_cluster_t mfirst[FILE_CHAIN_MAX_SEGS];
    uint32_t mlen[FILE_CHAIN_MAX_SEGS];
} stfs_meta_file_read_work_t;

static stfs_status_t stfs_meta_file_read_impl(stfs_handle_t volume, const stfs_read_options_t *opts,
                                  stfs_read_result_t *out, stfs_meta_file_read_work_t *ws);

stfs_status_t stfs_meta_file_read(stfs_handle_t volume, const stfs_read_options_t *opts,
                                  stfs_read_result_t *out)
{
    stfs_meta_context_t *work_ctx;
    stfs_meta_file_read_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (stfs_meta_file_read_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_file_read_impl(volume, opts, out, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t stfs_meta_file_read_impl(stfs_handle_t volume, const stfs_read_options_t *opts,
                                  stfs_read_result_t *out, stfs_meta_file_read_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_file_attrs_t at;
    stfs_meta_dirview_t dv;
    stfs_subject_t chunk_subj;   /* 条目所在块的主体（≠ 目录自身主体） */
    stfs_meta_dir_head_t dh;

    stfs_meta_file_head_t fh;

    uint64_t requested = 0u;
    uint64_t readable;
    uint32_t got = 0u;
    uint32_t i;
    uint32_t pack_member_rd = 0u;   /* B2 步骤 4：pack 成员的读游标已在头校验链里建好 */
    stfs_status_t rc;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (opts->verify != (uint32_t)STFS_VERIFY_NONE) {
        /* 无校验/修复实现 ⇒ 如实不支持（不假装校验过） */
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (opts->segments == NULL || opts->segment_count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->base == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    slot = stfs_meta_slot_of(opts->handle, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    at.struct_size = STFS_META_ATTR_REC_BYTES;
    rc = file_attr_load(volume, slot, &at, &dv, &dh, ctx->obj_scratch, &got, &chunk_subj);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 分段请求总长（溢出即拒，不静默绕回）。 */
    for (i = 0u; i < opts->segment_count; i++) {
        if (opts->segments[i].length > UINT64_MAX - requested) {
            return STFS_ERR_INVALID_ARG;
        }
        requested += opts->segments[i].length;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->repaired = 0u;
    out->bad_clusters = 0u;
    out->affected_count = 0u;
    out->affected = NULL;
    (void)opts->bypass_cache;   /* 本层每次都重读盘上载荷 ⇒ "绕过缓存"天然成立（不假装有缓存） */

    /* 尺寸为 0：从任意 offset 读到的都是 EOF ⇒ 0 字节，且**不触碰**调用方缓冲 */
    if (at.size_bytes == 0u) {
        out->bytes_read = 0u;
        return STFS_OK;
    }
    readable = (opts->offset >= at.size_bytes) ? 0u : (at.size_bytes - opts->offset);
    if (opts->offset > at.size_bytes || readable < requested) {
        /*
         * 越界偏移 / 超出 EOF 的请求：`allow_partial` 是"允许短读"的显式开关
         * （文档只给了名字）。推导：允许 ⇒ 如实返回读到的字节数（POSIX 短读）；
         * 不允许 ⇒ 分类错误 `INVALID_ARG`，**绝不静默截断**。
         */
        if (opts->allow_partial == 0u) {
            return STFS_ERR_INVALID_ARG;
        }
    }
    /* 取文件对象载荷（含两种布局的入口指针）。 */
    for (i = 0u; i < sizeof(ws->fbuf); i++) {
        ws->fbuf[i] = 0u;
    }
    rc = stfs_meta_subject_read(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, NULL);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
    if (rc != STFS_OK) {
        return rc;
    }
    if (fh.block_kind == 0u) {
        STFS_RET_CORRUPT();   /* size != 0 却报"无数据" ⇒ 头与属性记录打架 */
    }
    if (fh.first_blk == 0u) {
        /* 载荷内布局：数据区装不下权威尺寸 ⇒ 自相矛盾（比"静默截断"更该被拒） */
        uint64_t avail = (got > (STFS_META_FILEHEAD_BYTES + STFS_META_FILE_BLOCKHEAD_BYTES))
                             ? (uint64_t)(got - STFS_META_FILEHEAD_BYTES -
                                          STFS_META_FILE_BLOCKHEAD_BYTES)
                             : 0u;
        if (at.size_bytes > avail) {
            STFS_RET_CORRUPT();
        }
    } else if (file_head_is_v2(&fh) != 0u) {
        /*
         * ★ v2：**以位置映射为权威**校验块序（链只作交叉校验）——
         *   闭合 R1b 崩溃窗口：末块 next 已改成"待提交的新块"时，已提交的旧头 + 旧映射
         *   仍完整描述旧文件 ⇒ 必须读得出来（v1 判据⑥ 在这里会把可读状态误判成 CORRUPT）。
         *   其余牙齿（指针域内 / 已分配 / used≤cap / 非末块满 / 非末块 next 交叉校验 / Σused≥size）
         *   逐条保留在 `file_map_validate` 里。
         */


        uint32_t mn = 0u;

        rc = file_map_load_all(ctx, fh.map_blk, fh.block_count, ws->mfirst, ws->mlen,
                               (uint32_t)FILE_CHAIN_MAX_SEGS, &mn);
        if (rc != STFS_OK) {
            return rc;
        }
        if (ctx->map_validate_scope == (uint8_t)STFS_META_MAP_SCOPE_FULL) {
            rc = file_map_validate(ctx, &fh, ws->mfirst, ws->mlen, mn, at.size_bytes, 1u);
            /*   check_alloc=1：**数据读路径**按契约查分配状态（与 v1 判据② 对齐） */
        } else {
            /*
             * ★ 批 1-①（2026-12-02）：**按范围校验**（默认）。
             *   改前无条件校验整条链 ⇒ 读 4 KiB 也要读 67.7 MB（实测 64 MiB 文件 511 次 128 KiB 批读）。
             *   比例化后：成本 ∝ 本次读覆盖的块（+ 最小比例 8 块），范围内的块照样逐簇验 CRC、
             *   查分配位；范围外的块**本来就不在这次操作的范围内**。整图入口保留给 full / 自检 / scrub。
             */
            uint64_t rb0 = 0u;
            uint64_t rb1 = 0u;
            uint64_t vlen = requested;

            if (vlen == 0u) { vlen = 1u; }
            if (opts->offset < at.size_bytes) {
                uint64_t left = at.size_bytes - opts->offset;
                if (vlen > left) { vlen = left; }
            } else {
                vlen = 1u;
            }
            file_map_range_of(file_block_cap(ctx), fh.block_count, opts->offset, vlen,
                              ctx->map_validate_min_blocks, &rb0, &rb1);
            rc = file_map_validate_range(ctx, &fh, ws->mfirst, ws->mlen, mn, 1u, rb0, rb1);
        }
        if (rc != STFS_OK) {
            return rc;
        }
        /*
         * ★ 三源一致（维护者 2026-11-13）：**映射块数 == fh.block_count == ceil(size / cap)**。
         *
         * 为什么需要这一条：`file_map_validate` 只验「映射 ≥ 尺寸」（够读），
         *   **不验「尺寸本身是不是权威」**。现场（chain_e2e）：属性记录说 64 块、文件头说 81 块，
         *   两头各自自洽 ⇒ 读路径按 64 块读满、rc=0，把「少给 2.2 MB」当成功。
         * 代价：只用已加载的映射段（零额外 IO）。
         * 失败时打印三数（map_blocks / fh.block_count / size_blocks），免得只说"坏了"、
         *   说不出"谁跟谁不一致"。三个数的打印沿用本文件既有的 [CORRUPT] 设施口径
         *   （-DSTFS_META_TRACE_CORRUPT 打开时可见）。
         */
        {
            uint64_t map_blocks = 0u;
            uint64_t mb_cap = (uint64_t)file_block_cap(ctx);
            uint64_t size_blocks = (mb_cap == 0u) ? 0u : ((at.size_bytes + mb_cap - 1u) / mb_cap);
            uint32_t q;

            for (q = 0u; q < mn; q++) {
                map_blocks += (uint64_t)ws->mlen[q];
            }
            if (map_blocks != (uint64_t)fh.block_count || map_blocks != size_blocks) {
#ifdef STFS_META_TRACE_CORRUPT
                (void)fprintf(stderr, "[MISMATCH] map_blocks=%llu fh.block_count=%u size_blocks=%llu size=%llu cap=%llu\n",
                              (unsigned long long)map_blocks, (unsigned)fh.block_count,
                              (unsigned long long)size_blocks, (unsigned long long)at.size_bytes,
                              (unsigned long long)mb_cap);
#endif
                STFS_RET_CORRUPT();
            }
        }
    } else if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK) {
        /*
         * ★ B2（步骤 4）**pack 成员**：`map_version == PACK`、`map_blk == 0` —— 成员档不持有
         *   数据簇，块序/长度的真相在**共享 pack 的成员表行**里 ⇒ "校验"与"建游标"是同一件事，
         *   全部下移到 `file_reader_init_pack()`（整包校验 + 行定位 + 块数交叉核），
         *   本函数**不复制第二套判据**。仓位与普通文件的分段填充循环完全共用（它是"块边界"
         *   驱动的，而 mode 3 的 `avail` 恰好给出"成员还剩多少字节"这一**同一个语义**）。
         *
         * `at.size_bytes > row.data_len`（属性记录比成员数据长）由既有那条
         *   "链上已无可用字节 ⇒ `CORRUPT`"如实开火（**不静默短读**）—— 这里不再预判一遍。
         */
        rc = file_reader_init_pack(ctx, &fh, slot->subject.a, &ws->rd);
        if (rc != STFS_OK) {
            return rc;
        }
        pack_member_rd = 1u;
    }
    /* 批 R1-v1退役：v1 链的 `file_chain_validate` 分支已删除 —— 独立簇文件必有位置映射
     * （头闸门保证），块序/容量判据由上面的 `file_map_validate` 一条路回答 ✓。 */
    if (pack_member_rd == 0u) {
        rc = file_reader_init(ctx, ws->fbuf, got, &fh, &ws->rd);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    /* 按段填充：文件字节从 `opts->offset` 起顺序取，段 i 落在 `base + segments[i].offset`。 */
    {
        uint64_t remaining = readable;
        uint64_t file_off = opts->offset;
        uint32_t filled_total = 0u;

        for (i = 0u; i < opts->segment_count && remaining > 0u; i++) {
            uint64_t want = opts->segments[i].length;
            uint8_t *dst = opts->base + (size_t)opts->segments[i].offset;
            uint64_t done = 0u;

            if (want > remaining) {
                want = remaining;
            }
            /*
             * 链上按**块**搬运：`file_reader_read` 不跨块（跨块请求会被它判为
             * 调用方语义错），因此这里按块边界分片，块边界由 `file_reader_avail` 给出。
             */
            while (done < want) {
                uint64_t avail = 0u;
                uint32_t take;
                rc = file_reader_avail(&ws->rd, file_off, &avail);
                if (rc != STFS_OK) {
                    return rc;
                }
                if (avail == 0u) {
                    STFS_RET_CORRUPT();   /* 链上已无可用字节 ⇒ 链短于权威尺寸 */
                }
                take = (uint32_t)((want - done > avail) ? avail : (want - done));
                rc = file_reader_read(&ws->rd, file_off, take, dst + (size_t)done);
                if (rc != STFS_OK) {
                    return rc;
                }
                file_off += take;
                done += take;
                filled_total += take;
            }
            remaining -= done;
        }
        out->bytes_read = (uint64_t)filled_total;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 5. 数据落盘：**唯一**的"旧内容 + 覆盖写 → 新布局 → 提交"路径
 *
 * 写与截断共用它（截断 = `write_len == 0` 的重新布局），因此
 * "载荷内 / 独立簇块链"两种布局的分界、CoW 顺序、旧簇释放顺序**只有一处实现**。
 * ========================================================================== */

/**
 * 把一个新数据块的**数据区**按三分填满：覆盖写区间 / 旧内容 / 空洞补 0。
 *
 * 为什么分片而不是整块 memcpy：块容量随簇几何变化（`payload_bytes − 16`），整块缓冲
 * 会需要运行期大小的缓冲 —— 与 INV-2 冲突。512 B 搬运块 + 30 的字节范围 IO 即可。
 */
static stfs_status_t file_block_fill(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                    uint64_t block_off, uint32_t used, uint64_t write_off,
                                    const uint8_t *write_base, uint64_t write_len,
                                    uint64_t old_size, const uint8_t *blockhead, file_reader_t *rd)
{
    uint8_t chunk[512];
    uint8_t *asmb = NULL;
    uint32_t mark = 0u;
    uint32_t arena = 0u;
    stfs_status_t rc = STFS_OK;
    uint64_t wend = write_off + write_len;
    uint64_t pos = 0u;

    /*
     * ★ 2026-11-13（设计裁定）：把「512 B 一段一段 patch」合成「**一次整簇写**」。
     *
     * 为什么要合：30 的**部分范围写**要做整簇读-改-写 ⇒ 8 段 patch 就是整簇被写 8 次，
     *   加块头那次共 **9 次**（实测：同一簇 9 次整簇写，内容每版多 512 B）。
     * 缓冲从哪里来：**工作区**（运行期大小）。不用栈数组：uint8_t buf[payload] 会打红
     *   file_append_fast_impl 栈帧 <= 2048 B 的既有判据；也不用 io_scratch：它被批量路径
     *   共用，而且在这条回退路径上**本来就是 NULL**。
     * 回退：used 超出文件块数据区上限、或工作区拿不到 ⇒ **不裁**，保留原 512 B 循环，
     *   行为与改动前逐字相同（这是不改变语义的证明形状）。
     */
    /*
     * ★ 前置条件必须**显式**：块头由调用方给（唯一调用点永远传 bhdr）—— 缺了就是**调用方编程错误**，
     *   不是「块头可以为空」。把它并进「能不能走合并写」的条件（而不是 memset 0 兜底）：
     *   写 0 会把编程错误**掩盖成看起来正常的坏块**，并且会让工作区里的残留字节有机会落盘（数据泄漏）。
     *   所以 blockhead == NULL ⇒ 不走合并写、退回老路径，让错误保持可见。
     */
    if (blockhead != NULL &&
        ctx->payload_bytes > 16u &&
        (uint64_t)used <= (uint64_t)(ctx->payload_bytes - 16u) &&
        (uint64_t)STFS_META_FILE_BLOCKHEAD_BYTES + (uint64_t)used <= (uint64_t)ctx->payload_bytes) {
        mark = ctx->work_used;
        asmb = (uint8_t *)stfs_meta_work_acquire(ctx,
                                                 (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + used);
        if (asmb == NULL) {
            ctx->work_used = mark;   /* 申请失败也要恢复：不让工作区位置漂移 */
        } else {
            arena = 1u;
            /* 块头也放进同一笔写（维护者 2026-11-13 第二处）：范围 [0, HEAD+used) ⇒ 30 只做一次整簇 RMW。
             * 崩溃语义：合并前「头已写、数据缺」是**头对的坏块**（靠 CRC 判坏）；
             *   合并后未完成时是**旧块原样**或**新块完整** ⇒ 严格更好，与改前不是一个形状（如实写明）。 */
            /* 前置条件已保证 blockhead != NULL ⇒ 这里无条件拷贝，不留未初始化前缀 */
            memcpy(asmb, blockhead, (size_t)STFS_META_FILE_BLOCKHEAD_BYTES);
        }
    }
    if (arena == 0u && blockhead != NULL) {
        /* 回退路径：保持与改动前逐字相同的写序（先块头、再 512 B 分段写数据区） */
        rc = file_block_io(ctx, cluster, 0u, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, NULL,
                           blockhead, 0u);
        if (rc != STFS_OK) {
            goto done;
        }
    }

    while (pos < used) {
        uint64_t foff = block_off + pos;
        uint32_t take;

        if (foff >= write_off && foff < wend) {
            uint64_t span = wend - foff;
            if (span > (uint64_t)(used - pos)) {
                span = (uint64_t)(used - pos);
            }
            take = (uint32_t)span;
            if (arena != 0u) {
                memcpy(asmb + (size_t)STFS_META_FILE_BLOCKHEAD_BYTES + (size_t)pos,
                       write_base + (size_t)(foff - write_off), (size_t)take);
            } else {
                rc = file_block_io(ctx, cluster,
                                   STFS_META_FILE_BLOCKHEAD_BYTES + (uint32_t)pos, take, NULL,
                                   write_base + (size_t)(foff - write_off), 0u);
            }
        } else {
            uint64_t limit = (foff < write_off) ? (write_off - foff) : (uint64_t)(used - pos);
            if (limit > (uint64_t)(used - pos)) {
                limit = (uint64_t)(used - pos);
            }
            if (limit > (uint64_t)sizeof(chunk)) {
                limit = (uint64_t)sizeof(chunk);
            }
            take = (uint32_t)limit;
            if (take == 0u) {
                /* 不前进就等于死循环 ⇒ 宁可如实报错（守卫保留，只是改成走统一出口） */
                rc = STFS_CORRUPT_CODE();
                goto done;
            }
            if (foff >= old_size) {
                memset(chunk, 0, (size_t)take);   /* 空洞补 0（写明语义） */
            } else {
                uint32_t got_old = take;
                if ((uint64_t)got_old > old_size - foff) {
                    got_old = (uint32_t)(old_size - foff);
                }
                rc = file_reader_read(rd, foff, got_old, chunk);
                if (rc != STFS_OK) {
                    goto done;
                }
                if (got_old < take) {
                    memset(chunk + got_old, 0, (size_t)(take - got_old));
                }
            }
            if (arena != 0u) {
                memcpy(asmb + (size_t)STFS_META_FILE_BLOCKHEAD_BYTES + (size_t)pos, chunk,
                       (size_t)take);
            } else {
                rc = file_block_io(ctx, cluster,
                                   STFS_META_FILE_BLOCKHEAD_BYTES + (uint32_t)pos, take, NULL, chunk,
                                   0u);
            }
        }
        if (rc != STFS_OK) {
            goto done;
        }
        pos += take;
    }
    if (arena != 0u) {
        /* 整块只落一次（含块头）：30 侧只做一次整簇读-改-写（原先是块头 1 次 + 每 512 B 一次） */
        rc = file_block_io(ctx, cluster, 0u,
                           (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + used, NULL, asmb, 0u);
    }
done:
    if (arena != 0u) {
        ctx->work_used = mark;   /* 异常安全：所有出口（成功/失败/守卫）都恢复工作区 */
    }
    return rc;
}

/* ==========================================================================
 * 4b. ★ R1b：**纯追加快路**（`write_off == 文件当前大小` ⇒ 只写增量）
 *
 * 为什么需要它（代价面）：既有实现把"新尺寸的整条链"重写一遍 —— 旧块逐字节重读、重排到新链。
 * 8 MiB 纯追加在 4 KiB 簇下的**实测**放大是 写 10.07× / 读 19.13×（判据要求 ≤ 2.00× / ≤ 0.25×）。
 * 纯追加在语义上不需要动任何**既有块**（追加 = 旧内容是新内容的前缀），故只要把"新块接在旧末块
 * 之后 + 映射增量"写下来即可 ⇒ 放大回到 ~1×。
 *
 * 触发判据（设计条 1，逐条给出理由；任一条不成立 ⇒ **原路回退**到既有整链重排，语义不变）：
 *   ① `write_len > 0` 且 `write_off == old_size`：纯追加（覆盖写/空洞写不是追加，走旧路）；
 *   ② 旧头是**独立簇块链**（`first_blk != 0`）：载荷内布局没有"末块"可续，走旧路；
 *   ③ 旧头声明了**可用的映射**（`map_version == 1 且 map_blk != 0`）：只有映射能 O(1) 定位末块
 *      （设计条 2：由映射**末段**取 `first + len − 1`）；顺链定位末块是 O(块数)，正是要消除的代价。
 *
 * 顺序与回收（设计条 5/6/7）：
 *   ① 申请**增量**簇（连续优先、几何退化；与链式写**共用** `file_alloc_blocks`）→ 写新块（无人引用）；
 *   ② 申请并写**新映射块**（同样无人引用）；映射 = 旧段表 + 新增段，**按物理邻接合并**；
 *   ③ 把新字节写进旧末块的**剩余容量**（旧头此时仍说 used=lused ⇒ 旧视图仍自洽）；
 *   ④ 就地改写旧末块块头 —— **只改 `used`**（T12：v2 块头里没有 next，末块标记也不是判据）
 *      ——**这是唯一一处就地改旧结构**；
 *   ⑤ 同一事务提交"属性记录（权威尺寸）+ 文件对象新头（first_blk 不变、block_count 增、map_blk 指新映射块）"；
 *   ⑥ 提交成功后才释放**旧映射块**；旧**数据块一个簇都不释放**（新头继续引用它）。
 *
 * 崩溃一致性（设计条 8：如实论证 + **代价**声明）：
 *   · 提交前：旧文件头与旧映射块**都没动** ⇒ 旧头 + 旧映射仍完整描述旧版本；新块/新映射块
 *     无人引用 ⇒ 它们存在与否都不影响旧视图；
 *   · 提交点：`stfs_meta_txn_commit` 是**唯一**的可见性翻转（属性记录 + 新头同事务）；
 *   · 提交后才释放旧映射块（设计条 7）；旧数据块不释放（新头继续引用）。
 *   · ★ T12 起第 ④ 步**不再是布局变更**（v2 块头没有 next ⇒ 没有"链指针被提前改写"这回事）：
 *     唯一可能落盘的中间态是"旧末块 `used` 变大"，而旧视图的读只用到 `used ≤ cap`（本步保证
 *     `lused + fill ≤ cap`）与 Σused ≥ 旧 size（变大只会更满足）⇒ **旧视图永远自洽** ✓
 *     ⇒ T6 那个"已改 next、未提交"的窗口**随字段被物理删除而消失**（不是靠读路径绕过它）✓。
 *   · **代价（谁付 / 在哪付 / 多大 / 适用范围）**：追加窗口内掉电不再产生"读不出旧版本"的形态；
 *     残余代价只有**空间**——新块/新映射块已落盘但无人引用时掉电 ⇒ 那些簇要等包 70 回收
 *     （与 v1 整链重排同一性质，且更小：只多"增量簇 + 1 个映射块"）。
 *     **进程内**失败由 `append_abort` 就地复原（先复原 `used`、再释放新块）⇒ 失败路径零残留 ✓。
 * ========================================================================== */

/** 把一段物理区间并进"位置映射"段表；与上一段**物理紧邻** ⇒ 合并（位置为权威，不是申请历史）。 */
static uint32_t file_run_append(stfs_cluster_t *first, uint32_t *len, uint32_t *n, uint32_t cap,
                                stfs_cluster_t f, uint32_t c)
{
    if (c == 0u) {
        return 1u;
    }
    if (*n != 0u && first[*n - 1u] + len[*n - 1u] == f) {
        len[*n - 1u] += c;
        return 1u;
    }
    if (*n >= cap) {
        return 0u;                       /* 段表放不下 ⇒ 如实失败（调用方回退，绝不截断映射） */
    }
    first[*n] = f;
    len[*n] = c;
    *n += 1u;
    return 1u;
}

/**
 * 纯追加快路。`*out_applied == 0` ⇒ **不适用/不可用**，调用方必须原路回退整链重排（语义不变）；
 * `*out_applied == 1` ⇒ 本函数已把"写新块 → 提交 → 释放旧映射块"整条顺序走完，返回值即结果。
 */
typedef struct file_append_fast_work {
    stfs_cluster_t mfirst[FILE_CHAIN_MAX_SEGS];
    uint32_t mlen[FILE_CHAIN_MAX_SEGS];
    file_chain_seg_t segs[FILE_CHAIN_MAX_SEGS];
    stfs_cluster_t nfirst[FILE_CHAIN_MAX_SEGS];
    uint32_t nlen[FILE_CHAIN_MAX_SEGS];
} file_append_fast_work_t;

static stfs_status_t file_append_fast_impl(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                      uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                      const uint8_t *write_base, uint64_t write_len,
                                      const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                      uint32_t plen, const stfs_meta_dir_head_t *dh,
                                      const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at,
                                      uint32_t *out_applied, file_append_fast_work_t *ws);

static stfs_status_t file_append_fast(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                      uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                      const uint8_t *write_base, uint64_t write_len,
                                      const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                      uint32_t plen, const stfs_meta_dir_head_t *dh,
                                      const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at,
                                      uint32_t *out_applied)
{
    stfs_meta_context_t *work_ctx;
    file_append_fast_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_append_fast_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_append_fast_impl(volume, slot, new_size, old_size, write_off, write_base, write_len, old_head, pbuf, plen, dh, chunk_subj, at, out_applied, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_append_fast_impl(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                      uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                      const uint8_t *write_base, uint64_t write_len,
                                      const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                      uint32_t plen, const stfs_meta_dir_head_t *dh,
                                      const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at,
                                      uint32_t *out_applied, file_append_fast_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t cap = file_block_cap(ctx);


    uint32_t mn = 0u;
    stfs_cluster_t last = 0u;
    uint32_t lused = 0u;
    uint32_t space;
    uint32_t fill;
    uint64_t rest;        /* 剩余字节数：曾窄化到 u32 ⇒ 那次窄化才是 4 GiB 墙的真因 */
    uint64_t n_new64;
    uint32_t n_new;

    uint32_t nseg = 0u;
    uint32_t got = 0u;
    stfs_cluster_t new_map = 0u;


    uint32_t nn = 0u;
    uint8_t  fhbuf[STFS_META_FILEHEAD_BYTES];
    uint8_t  bhdr[STFS_META_FILE_BLOCKHEAD_BYTES];
    uint32_t tail_hdr_touched = 0u;
    const uint8_t *new_payload = NULL;
    uint32_t new_payload_len = 0u;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint32_t i;
    stfs_status_t rc;

    *out_applied = 0u;

    /* ---- 触发判据（设计条 1）----------------------------------------------------- */
    if (write_len == 0u || write_off != old_size || write_len > (UINT64_MAX - old_size) ||
        new_size != (old_size + write_len) || cap == 0u || old_head->block_kind != 1u ||
        old_head->first_blk == 0u || file_head_is_v2(old_head) == 0u) {
#ifdef STFS_META_TRACE_CORRUPT
        (void)fprintf(stderr,
                      "[FAST] gate=trigger write_off=%llu old_size=%llu write_len=%llu new_size=%llu cap=%u kind=%u first_blk=%u v2=%u\n",
                      (unsigned long long)write_off, (unsigned long long)old_size,
                      (unsigned long long)write_len, (unsigned long long)new_size, (unsigned)cap,
                      (unsigned)old_head->block_kind, (unsigned)old_head->first_blk,
                      (unsigned)file_head_is_v2(old_head));
#endif
        return STFS_OK;
    }
    /*
     * ---- 读映射块（设计条 2 的前提）。任何一步不可信 ⇒ 回退，绝不猜 -----------------
     * 用 `file_map_load`（映射读入的**唯一实现**）：这里不再自带一套"读块头 + 校验 + 解码"，
     * 否则与数据读路径/`extents` 的映射语义迟早漂移（同一份映射被三处各解释一遍 ✗）。
     */
    stfs_debug_site = "map-load";
    stfs_debug_append_mn = 0u;
    stfs_debug_append_nnew = 0u;
    stfs_debug_append_nseg = 0u;
    stfs_debug_append_nn = 0u;
    stfs_debug_append_applied = 0u;
    rc = file_map_load_all(ctx, old_head->map_blk, old_head->block_count, ws->mfirst, ws->mlen,
                           (uint32_t)FILE_CHAIN_MAX_SEGS, &mn);
    if (rc != STFS_OK) {
#ifdef STFS_META_TRACE_CORRUPT
        (void)fprintf(stderr, "[FAST] gate=map-load rc=%d map_blk=%u block_count=%u\n",
                      (int)rc, (unsigned)old_head->map_blk, (unsigned)old_head->block_count);
#endif
        return STFS_OK;                        /* 映射不可用 ⇒ 回退整链重排（既有路径会重建映射） */
    }
    if (ws->mfirst[0] != old_head->first_blk) {
#ifdef STFS_META_TRACE_CORRUPT
        (void)fprintf(stderr, "[FAST] gate=map-first mfirst0=%u first_blk=%u\n",
                      (unsigned)ws->mfirst[0], (unsigned)old_head->first_blk);
#endif
        return STFS_OK;                       /* 映射首段与头不符 ⇒ 映射不可信 */
    }
    {
        uint64_t sum = 0u;

        for (i = 0u; i < mn; i++) {
            sum += (uint64_t)ws->mlen[i];
        }
        if (sum != (uint64_t)old_head->block_count) {
#ifdef STFS_META_TRACE_CORRUPT
            (void)fprintf(stderr, "[FAST] gate=sum-mismatch sum=%llu block_count=%u mn=%u\n",
                          (unsigned long long)sum, (unsigned)old_head->block_count, (unsigned)mn);
#endif
            return STFS_OK;                   /* 段长之和必须等于链长（映射自洽判据） */
        }
    }
    last = ws->mfirst[mn - 1u] + ws->mlen[mn - 1u] - 1u;   /* 设计条 2：末块 = 末段的最后一个簇 */
    if (file_cluster_ok(ctx, last) == 0u) {
        return STFS_OK;
    }
    /*
     * ★ T12：末块块头按 **v2 布局**读 —— **没有 next 字段**可查（"末块 next 必须为 0"这一条随字段
     *   一起消失 ✓），"末块标记"也不是判据（T6：它正是快路就地改写时会动的位）。
     *   位置真相在映射的末段 ✓。这里只保留"读得出 + `used ≤ cap`"两条**结构前提**；
     *   不满足 ⇒ 如实回退整链重排（不猜）。
     */
    rc = file_block_read_hdr(ctx, last, FILE_BH_V2, NULL, &lused, NULL);
    if (rc != STFS_OK || lused > cap) {
#ifdef STFS_META_TRACE_CORRUPT
        (void)fprintf(stderr, "[FAST] gate=last-used rc=%d lused=%u cap=%u last=%u\n",
                      (int)rc, (unsigned)lused, (unsigned)cap, (unsigned)last);
#endif
        return STFS_OK;
    }
    /*
     * 设计条 3/4/5 的几何：先尽量填满旧末块的剩余容量（space = cap − lused），只有真装不下
     * 才申请**增量**簇：n_new = ceil(rest / cap)。n_new == 0 ⇒ 只改这一块（不动链、不动映射）。
     */
    space = cap - lused;
    fill = (write_len < (uint64_t)space) ? (uint32_t)write_len : space;
    rest = write_len - (uint64_t)fill;
    n_new64 = (rest == 0u)
                  ? 0u
                  : (rest / (uint64_t)cap + ((rest % (uint64_t)cap) != 0u ? 1u : 0u));
    if (n_new64 > (uint64_t)UINT32_MAX ||
        (uint64_t)old_head->block_count + n_new64 > (uint64_t)UINT32_MAX) {
        /* 块数（计数域 u32）装不下 ⇒ 本快路不适用，回退整链重排（由它如实 NO_SPACE 拒） */
        return STFS_OK;
    }
    n_new = (uint32_t)n_new64;
    stfs_debug_append_mn = (unsigned)mn;
    stfs_debug_append_nnew = (unsigned)n_new;

    if (n_new > 0u) {
        stfs_debug_site = "alloc-blocks";
        rc = file_alloc_blocks(ctx, n_new, ws->segs, FILE_CHAIN_MAX_SEGS, &nseg, &got);
        if (rc != STFS_OK) {
            /*
             * 真失败（多数是 NO_SPACE）：此刻旧头/旧链/旧映射**一个字节都没动** ⇒ 如实上浮。
             * 为什么不上浮后仍回退：整链重排要申请的簇**更多**（old + n_new），必然同样失败。
             */
            *out_applied = 1u;
#ifdef STFS_META_TRACE_CORRUPT
            (void)fprintf(stderr, "[ALLOC] fast-write applied=1 rc=%d got=%u nseg=%u n_new=%u\n",
                          (int)rc, (unsigned)got, (unsigned)nseg, (unsigned)n_new);
#endif
            return rc;
        }
        /* 设计条 6：映射 = 旧段表 + 新增段，按物理邻接合并；放不下 ⇒ 先归还增量簇再回退 */
        for (i = 0u; i < mn; i++) {
            if (file_run_append(ws->nfirst, ws->nlen, &nn, (uint32_t)FILE_CHAIN_MAX_SEGS, ws->mfirst[i],
                                ws->mlen[i]) == 0u) {
#ifdef STFS_META_TRACE_CORRUPT
                (void)fprintf(stderr, "[FAST] gate=merge-fail(旧映射) i=%u mn=%u nn=%u\n",
                              (unsigned)i, (unsigned)mn, (unsigned)nn);
#endif
                file_chain_release_segs(ctx, ws->segs, nseg);
                return STFS_OK;
            }
        }
        for (i = 0u; i < nseg; i++) {
            if (file_run_append(ws->nfirst, ws->nlen, &nn, (uint32_t)FILE_CHAIN_MAX_SEGS,
                                ws->segs[i].first, ws->segs[i].count) == 0u) {
#ifdef STFS_META_TRACE_CORRUPT
                (void)fprintf(stderr, "[FAST] gate=merge-fail(新段) i=%u nseg=%u nn=%u\n",
                              (unsigned)i, (unsigned)nseg, (unsigned)nn);
#endif
                file_chain_release_segs(ctx, ws->segs, nseg);
                return STFS_OK;
            }
        }
        stfs_debug_append_nseg = (unsigned)nseg;
        stfs_debug_append_nn = (unsigned)nn;
        /* ★防御：合并后段数超过快路上限 ⇒ 回退整链重排（不静默截断、不越界） */
        if (nn > (uint32_t)FILE_CHAIN_MAX_SEGS) {
#ifdef STFS_META_TRACE_CORRUPT
            (void)fprintf(stderr, "[FAST] gate=nn-over nn=%u mn=%u nseg=%u\n",
                          (unsigned)nn, (unsigned)mn, (unsigned)nseg);
#endif
            file_chain_release_segs(ctx, ws->segs, nseg);
            return STFS_OK;
        }
        /*
         * ★ B1（段表链化）：这里**不再**自己编码映射块 —— 真正的"按 128 切片 + 串链 + 带 trailer"
         *   由写侧**唯一**实现 `file_map_chain_emit` 完成（本函数再编一遍就是第二套写映射实现 ✗）。
         *   `nn == 0` 结构上到不了（`n_new > 0` ⇒ `nseg ≥ 1` ⇒ `nn ≥ 1`），留作防御：无段可映射
         *   ⇒ 归还增量簇、退让给整链重排（既有语义）。
         */
        if (nn == 0u) {
            file_chain_release_segs(ctx, ws->segs, nseg);
            return STFS_OK;
        }
    }

    /* ---- ① 新块先写（**无人引用**；新分配已登记"未写" ⇒ 每块一次整簇写，无需先读盘）------- */
    if (n_new > 0u) {
        uint32_t k = 0u;
        uint32_t si;

        for (si = 0u; si < nseg; si++) {
            uint32_t j;

            for (j = 0u; j < ws->segs[si].count; ) {
                stfs_cluster_t cur = ws->segs[si].first + j;
                uint64_t remain = rest - (uint64_t)k * (uint64_t)cap;
                uint32_t used = (uint32_t)((remain > (uint64_t)cap) ? (uint64_t)cap : remain);
                stfs_st_io_result_t res;

                /* ★批写：同段连续、整块完整覆盖 ⇒ 8 簇/32KiB 一次写（与 100ms 超时相容）。 */
                {
                    /* 容量按**簇字节数**算（2026-11-13 修正）：30 的契约是 staging_len >= n * cluster_bytes，
                     * 而 cluster_bytes = payload_bytes + 8（簇头）；用 payload_bytes 当除数会高估 n，
                     * 导致 30 返回 BUFFER_TOO_SMALL、白跑一次组装后回退（不写坏，但白费）。 */
                    uint32_t clu_bytes = ctx->payload_bytes + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
                    uint32_t maxb = (ctx->io_scratch != NULL && ctx->payload_bytes != 0u)
                                        ? (uint32_t)(ctx->io_scratch_bytes / clu_bytes) : 0u;

                    {
                        uint32_t by_budget = (ctx->io_batch_bytes != 0u && ctx->payload_bytes != 0u)
                                                 ? (ctx->io_batch_bytes / ctx->payload_bytes) : 8u;
                        if (by_budget < 1u) { by_budget = 1u; }
                        if (by_budget < maxb) { maxb = by_budget; }
                    }
                    if (maxb > FILE_IO_BATCH_MAX) { maxb = FILE_IO_BATCH_MAX; }
                    if (used == cap && maxb >= 2u &&
                        (uint64_t)fill + ((uint64_t)k + 1u) * (uint64_t)cap <= write_len) {
                        uint32_t chunk = ws->segs[si].count - j;
                        uint32_t t;
                        uint8_t heads[FILE_IO_BATCH_MAX * STFS_META_FILE_BLOCKHEAD_BYTES];
                        stfs_st_io_result_t bres;

                        if (chunk > maxb) { chunk = maxb; }
                        for (t = 0u; t < chunk; t++) {
                            uint64_t rem2 = rest - ((uint64_t)k + (uint64_t)t) * (uint64_t)cap;
                            uint32_t u2 = (rem2 > (uint64_t)cap) ? cap : (uint32_t)rem2;
                            if (u2 != cap ||
                                (uint64_t)fill + ((uint64_t)k + (uint64_t)t + 1u) * (uint64_t)cap > write_len) {
                                chunk = t;
                                break;
                            }
                            file_blockhead_put(heads + (size_t)t * STFS_META_FILE_BLOCKHEAD_BYTES,
                                               FILE_BH_V2, 0u, cap,
                                               ((k + t + 1u) == n_new)
                                                   ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                        }
                        memset(&bres, 0, sizeof(bres));
                        bres.struct_size = (uint32_t)sizeof(bres);
                        if (chunk >= 2u &&
                            stfs_st_write_clusters_headed(ctx->storage_handle, cur, chunk,
                                                          heads,
                                                          (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                          write_base + (size_t)fill +
                                                              (size_t)k * (size_t)cap,
                                                          cap, ctx->io_scratch,
                                                          ctx->io_scratch_bytes,
                                                          (uint32_t)STFS_ST_PURPOSE_NORMAL, &bres) == STFS_OK) {
                            j += chunk;
                            k += chunk;
                            continue;
                        }
                    }
                }
                /*
                 * ★ T12：v2 布局 —— **不写 next** ✓（新块的块序由下面的新映射块回答）。
                 */
                file_blockhead_put(bhdr, FILE_BH_V2, 0u, used,
                                   (k + 1u == n_new)
                                       ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST
                                       : 0u);
                memset(&res, 0, sizeof(res));
                res.struct_size = (uint32_t)sizeof(res);
                rc = stfs_st_cluster_write_headed(
                    ctx->storage_handle, (stfs_cluster_t)cur, bhdr,
                    (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                    write_base + (size_t)((uint64_t)fill + (uint64_t)k * (uint64_t)cap), used,
                    (uint32_t)STFS_ST_PURPOSE_NORMAL, &res);
                if (rc != STFS_OK) {
                    stfs_debug_site = "bail-write";   /* 装置取证：写块失败后的退让点 */
                    stfs_debug_bail_rc = (int)rc;
                    file_chain_release_segs(ctx, ws->segs, nseg);   /* 尚无任何引用 ⇒ 归还 */
                    /*
                     * ★ 三分法（维护者 2026-11-13，FREEZE §K-1g 挖出的缺陷）：
                     *   退让换路的前提是「换路不会写出与本意不同的东西」。
                     *   NO_SPACE / BUFFER_TOO_SMALL 只是“这条路走不通”，换路等价 ⇒ 可退；
                     *   而 CORRUPT / INTEGRITY_UNCERTAIN / 未知 表示“盘上状态已不可信”
                     *   ⇒ 换路会写出第二份真相（另一条链、另一份映射），比直接失败严重得多。
                     *   所以只对前两类退让，其余原样上浮（fail-closed）。
                     *   历史：这里曾无条件 return STFS_OK，实测把 CORRUPT(-6) 吞掉、追加“成功”并改走整链重排。
                     */
                    if (rc == STFS_ERR_NO_SPACE || rc == STFS_ERR_BUFFER_TOO_SMALL) {
                        return STFS_OK;
                    }
                    return rc;
                }
                j += 1u;
                k += 1u;
            }
        }
        /* ---- ② 新映射链也先写（同样无人引用；CoW：整链重新发射，旧链一个字节都不碰 ✓）----- */
        {
            stfs_cluster_t mblk = 0u;

            /*
             * ★ B1（段表链化）写侧唯一实现：段数 ≤ 128 ⇒ **恰好 1 个**映射块（不回归多块 ✓）；
             *   段数 > 128 ⇒ 按 128 切片串链（见 `file_map_chain_emit`）。
             *   失败 ⇒ 发射器已把它的片块**全部**归还 ⇒ 本函数只需归还增量数据簇，然后**退让**给
             *   整链重排（快路是**可选**优化：既不假成功、也不编造错误码 —— 既有语义不变 ✓）。
             */
            rc = file_map_chain_emit(ctx, ws->nfirst, ws->nlen, nn, &mblk);
#ifdef STFS_META_TRACE_CORRUPT
    /* [MAP]（维护者 2026-11-13 要的关键行）：映射发射后，段数 / 映射块号。
     * 若这里 nseg 正常而**下一次 append 的 gate=map-load** ⇒ 「写成功但映射读不回」被证实。 */
    (void)fprintf(stderr, "[MAP] fast-append rc=%d nseg=%u nn=%u mblk=%u block_count=%llu\n",
                  (int)rc, (unsigned)nseg, (unsigned)nn, (unsigned)mblk,
                  (unsigned long long)((uint64_t)old_head->block_count + (uint64_t)n_new));
#endif
            if (rc != STFS_OK) {
                stfs_debug_site = "bail-map-emit";   /* 装置取证：映射发射失败后的退让点 */
                stfs_debug_bail_rc = (int)rc;
                file_chain_release_segs(ctx, ws->segs, nseg);
                /* 同写块那一处的三分法：CORRUPT/未知必须上浮，否则换路会写出第二份真相。 */
                if (rc == STFS_ERR_NO_SPACE || rc == STFS_ERR_BUFFER_TOO_SMALL) {
                    return STFS_OK;
                }
                return rc;
            }
            new_map = mblk;
        }
    }

    /*
     * ---- ②b 写后计数校验：**计划写 N 块 / 实际可读 N' 块**（2026-11-13，FREEZE §K-1b）----
     * 为什么必须有它：本缺陷的坏处不是"写失败"，而是**写调用全返回 OK、盘上却没有那批簇**
     *   （实测：先把目标簇预填 0xAA，失败轮之后 18 个簇里的 0xAA **原样还在**，而 30 报
     *    clusters_touched = 请求量）⇒ 只有**回读**能证明"数据真的落到了我们记的那批簇上"。
     * 为什么放在这里：新块与新映射块刚写完、**提交点还没落**（旧头/旧映射仍只描述旧版本）
     *   ⇒ 此刻发现不一致还能沿 `append_abort` 把整批**完整收回**：不留半份、不假成功。
     * 为什么只验**末块**：全量回读会把写放大 2×（成本说明见 §K-1b）；而"少写 / 落错地址"
     *   必然让**最后一块**先缺 —— 本缺陷实测正是第 16..33 块（末块 + 映射块）全缺。
     * 失败一律 `STFS_ERR_CORRUPT` + 印记：**这不是"重试一下就好"的错，是账实不符**。
     */
    if (n_new > 0u) {
        uint32_t sum = 0u, zz;
        stfs_cluster_t lastb;
        uint8_t vbh[STFS_META_FILE_BLOCKHEAD_BYTES];
        stfs_status_t vrc;

        for (zz = 0u; zz < nseg; zz++) {
            sum += ws->segs[zz].count;
        }
        lastb = (stfs_cluster_t)(ws->segs[nseg - 1u].first +
                                 (stfs_cluster_t)(ws->segs[nseg - 1u].count - 1u));
        stfs_debug_wc_plan = n_new;
        stfs_debug_wc_committed = sum;
#ifdef STFS_META_TRACE_CORRUPT
        /*
         * [K1B]：§K-1b 打算验哪一块 —— **lastb 与 n_new 必须同一行**。
         *   末块 = 第 n_new 个新块；今天两次“量错簇”都是**索引差 1**（落到旧尾块上）。
         */
        (void)fprintf(stderr, "[K1B] plan=%u commit=%u lastb=%u n_new=%u nseg=%u\n",
                      (unsigned)n_new, (unsigned)sum, (unsigned)lastb, (unsigned)n_new,
                      (unsigned)nseg);
#endif
        stfs_debug_wc_first_missing = (unsigned long long)lastb;
        stfs_debug_k1b_lastb = (unsigned long long)lastb;   /* 只写不清：干净路径也能取到 */
        if (sum != n_new || new_map == 0u) {
            stfs_debug_site = "write-count-mismatch";
            rc = STFS_ERR_CORRUPT;
            goto append_abort;
        }
        memset(vbh, 0, sizeof(vbh));
        /*
         * 读回末块块头（2026-11-13 修：参数传反了）。
         *   file_block_io(ctx, cluster, intra, len, dst, src, verify) 里 src != NULL 表示**写**。
         *   原来写的是 (…, NULL, vbh, …) ⇒ 把 16 B 零写到末块块头上，再把这块内存当读回结果解码
         *   ⇒ 每一轮都必然 CORRUPT（实测 12/12 轮 site=write-count-mismatch），快路因此从未成功。
         *   正确用法：dst = vbh（接收）、src = NULL（读）。
         */
        vrc = file_block_io(ctx, lastb, 0u, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, vbh, NULL,
                            0u);
        if (vrc == STFS_OK) {
            vrc = file_blockhead_get(vbh, FILE_BH_V2, NULL, NULL, NULL);
        }
        if (vrc != STFS_OK) {
            stfs_debug_site = "write-count-mismatch";
            rc = STFS_ERR_CORRUPT;
            goto append_abort;
        }
        stfs_debug_wc_first_missing = 0u;   /* 校验通过：没有缺失块 */
    }

    /*
     * 从这里起，新块/新映射块已在盘上 ⇒ 任何失败都必须自己回收（`append_abort`）。
     */
    *out_applied = 1u;
    stfs_debug_append_applied = 1u;

    /* ---- ③ 旧末块：先把新字节写进剩余容量（旧头仍说 used=lused ⇒ 旧视图仍自洽）---------- */
    /*
     * 设计条 3 写的是"payload + used，**一次写**"；实现上是**两次簇内字节范围写**，理由必须写明：
     * 新数据要落在块内偏移 16+lused，而 used 字段在块头偏移 4 —— 两者不邻接，要合成一次写就得
     * 先把旧数据 [16, 16+lused) 读进一个 `cap` 大的连续缓冲，那与 INV-2（零动态分配、缓冲由
     * 调用方提供）直接冲突。两次写各是一次簇内读-改-写 ⇒ 对追加的放大是**常数 2 簇**
     * （与追加长度无关）⇒ 8 MiB 纯追加下可忽略；这比"为了少两次 IO 而破 INV-2"更符合项目纪律。
     */
    if (fill > 0u) {
        rc = file_block_io(ctx, last, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + lused, fill, NULL,
                           write_base, 0u);
        if (rc != STFS_OK) {
            goto append_abort;
        }
    }
    /*
     * ---- ④ **唯一**一处就地改写旧结构：旧末块块头（设计条 5 的"一次块头写"）-------------
     *   ★ T12 后这里**只剩 `used` 一个字段在变**（v2 块头里没有 next、末块标记也不是判据）：
     *       新视图末端 = 旧末块（`used` 增大到 lused+fill，装不下时 n_new > 0 ⇒ 它变成"非末块"）；
     *       "哪个块是末块"由**新映射的末段**回答 ✓ —— 这个字段不再承担位置语义。
     *   ★ 先置位再写：30 层的终局写错误映射允许"写可能已落盘一半" ⇒ 复原必须**无条件**尝试。
     *   ★★ 崩溃窗口（T6 的"已改 next、未提交"）**随 next 被物理删除而消失**：这里改的 `used`
     *      只是"这一块用了多少字节"，而**旧头 + 旧映射**对旧尺寸的读只用到 `used ≤ cap` 与
     *      Σused ≥ 旧 size ⇒ 旧视图在任何时刻都自洽 ✓（新写入的字节全部落在旧 EOF 之后，读不到）。
     */
    tail_hdr_touched = 1u;
    file_blockhead_put(bhdr, FILE_BH_V2, 0u, lused + fill,
                       (n_new > 0u) ? 0u : (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST);
    rc = file_block_io(ctx, last, 0u, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, NULL, bhdr, 0u);
    if (rc != STFS_OK) {
        goto append_abort;
    }

    /* ---- ⑤ 属性记录（权威尺寸）+ 文件对象新头，**同一事务**提交（可见性在此翻转）-------- */
    at->size_bytes = new_size;
    at->alloc_bytes += (uint64_t)n_new * (uint64_t)ctx->ledger.cluster_size;
    at->reserved_bytes = 0u;
    at->modified_ns = stfs_meta_now_ns(ctx);
    rc = stfs_meta_attrs_area_put(pbuf + dh->attrs_off, dh->attrs_cap, slot->attrs_slot, at);
    if (rc != STFS_OK) {
        goto append_abort;
    }
    if (n_new > 0u) {
        if (stfs_meta_filehead_init(fhbuf, (uint32_t)sizeof(fhbuf)) == 0u) {
            rc = STFS_ERR_NO_SPACE;
            goto append_abort;
        }
        filehead_put_fields(fhbuf, (uint32_t)STFS_META_FILE_FLAG_LARGE, 1u, old_head->first_blk,
                            old_head->block_count + n_new);
        file_wr_u64(fhbuf + STFS_META_FILE_OFF_MAP_BLK, new_map);
        file_wr_u32(fhbuf + STFS_META_FILE_OFF_MAP_VERSION,
                    (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK);
        new_payload = fhbuf;
        new_payload_len = STFS_META_FILEHEAD_BYTES;   /* 头 40 B（B8 放宽后）✓ */
    }
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, chunk_subj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)chunk_subj->a, 0u, 0u, pbuf, plen);
    }
    if (rc == STFS_OK && new_payload != NULL) {
        /* n_new == 0 ⇒ 文件头逐字节不变，**不**给它排队（少一次对象写；语义完全相同）✓ */
        rc = stfs_meta_txn_stage_write(volume, &slot->subject, (uint32_t)STFS_META_OBJ_FILE,
                                       (uint64_t)slot->subject.a, 0u, 0u, new_payload,
                                       new_payload_len);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        goto append_abort;
    }
    /*
     * ---- ⑥ 提交成功 ⇒ **最后**释放旧映射**链**（设计条 7）-------------------------------
     *   旧**数据链一个簇都不释放**：新头继续引用它（first_blk 不变、block_count 只增）✓
     *   ⇒ `free_runs = 0`：只归还旧链的**每一个片块**（B1：链化后旧映射可能不止一个块）。
     */
    if (old_head->map_blk != 0u) {
        file_map_chain_release(ctx, old_head->map_blk, (uint64_t)old_head->block_count, 0u);
    }
    return STFS_OK;

append_abort:
#ifdef STFS_META_TRACE_CORRUPT
    /* [FAST] bail（维护者 2026-11-13 点名要的一行）：失败回收入口处的**判定点**与错误码。
     * site 取 stfs_debug_site（本文件各校验点都会先把它写成自己的名字）。 */
    (void)fprintf(stderr, "[FAST] bail site=%s rc=%d\n", stfs_debug_site, (int)rc);
#endif
    /*
     * 失败回收（严格按 70 §7.2「**指针更新必须先于旧块释放**」）：
     *   ① 先复原旧末块块头（`used` 回 lused；v2 没有 next 可复原 ⇒ 这一步只剩一个字段）⇒
     *      旧头 + 旧映射重新完整描述旧版本（把失败窗口就地收回）；
     *   ② 再释放新映射块与新块 —— 此时已没有任何指针引用它们 ✓；
     *   ③ 旧数据块、旧映射块都**不动**（仍归旧头所有）✓。
     * 属性记录只在内存 pbuf 里改过、事务已 abort ⇒ 无任何可见状态改变 ✓。
     */
    if (tail_hdr_touched != 0u) {
        file_blockhead_put(bhdr, FILE_BH_V2, 0u, lused,
                           (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST);
        (void)file_block_io(ctx, last, 0u, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, NULL, bhdr,
                            0u);
    }
    if (new_map != 0u) {
        /*
         * 新映射**链**无人引用 ⇒ 只归还它的**片块**（`free_runs = 0`：数据簇由下面按段归还 ✓）。
         * `block_count` = 新头声明的块数（旧 + n_new）—— 判据 F 的上界 ✓。
         */
        file_map_chain_release(ctx, new_map, (uint64_t)old_head->block_count + (uint64_t)n_new, 0u);
    }
    file_chain_release_segs(ctx, ws->segs, nseg);
    return rc;
}

/**
 * 把"旧内容 + 可选覆盖写"按 `new_size` 重新落盘（CoW），并在**同一个事务**里提交
 * "文件对象新版本 + 父目录属性记录"两个主体。
 *
 * 顺序纪律（照抄 `cow.c` 的提交顺序，理由同）：先写**没人引用**的新块（数据簇 + 文件
 * 对象新版本）⇒ 再写总账（提交点，可见性在此翻转）⇒ **最后**释放旧块。
 * "指针更新先于旧块释放"是开发包 `70` §7.2 的硬要求（否则中断后悬空引用）。
 *
 * @param old_payload     旧文件对象载荷缓冲（**载荷内布局时会被就地复用作新载荷**；
 *                        必须是 `STFS_META_FILE_PAYLOAD_BYTES` 大的缓冲）
 * @param old_payload_len `stfs_meta_subject_read` 报出的旧载荷长度
 * @param old_size        旧尺寸（**权威**，来自属性记录；调用方必须在本函数改 `at` 之前传进来）
 * @param pbuf/plen       父目录载荷（`ctx->obj_scratch`）与它的有效字节数
 * @param write_len       0 = 纯改尺寸（截断）；否则 [write_off, write_off+write_len) 取自 `write_base`
 */
typedef struct file_data_relayout_work {
    file_reader_t rd;
    uint8_t dbuf[STFS_META_DIR_CAP_BYTES];
    file_chain_seg_t map_segs[FILE_CHAIN_MAX_SEGS];
    stfs_cluster_t mfirst[FILE_CHAIN_MAX_SEGS];
    uint32_t mlen[FILE_CHAIN_MAX_SEGS];
} file_data_relayout_work_t;

static stfs_status_t file_data_relayout_impl(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                       uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                       const uint8_t *write_base, uint64_t write_len,
                                       uint8_t *old_payload, uint32_t old_payload_len,
                                       const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                       uint32_t plen, const stfs_meta_dir_head_t *dh,
                                       const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at, file_data_relayout_work_t *ws);

static stfs_status_t file_data_relayout(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                       uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                       const uint8_t *write_base, uint64_t write_len,
                                       uint8_t *old_payload, uint32_t old_payload_len,
                                       const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                       uint32_t plen, const stfs_meta_dir_head_t *dh,
                                       const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at)
{
    stfs_meta_context_t *work_ctx;
    file_data_relayout_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_data_relayout_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_data_relayout_impl(volume, slot, new_size, old_size, write_off, write_base, write_len, old_payload, old_payload_len, old_head, pbuf, plen, dh, chunk_subj, at, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_data_relayout_impl(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                       uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                       const uint8_t *write_base, uint64_t write_len,
                                       uint8_t *old_payload, uint32_t old_payload_len,
                                       const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                       uint32_t plen, const stfs_meta_dir_head_t *dh,
                                       const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at, file_data_relayout_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t  fhbuf[STFS_META_FILEHEAD_BYTES];
    const uint8_t *new_payload = old_payload;
    uint32_t new_payload_len = STFS_META_FILE_PAYLOAD_BYTES;
    uint64_t new_alloc = 0u;
    uint64_t new_reserved = 0u;
    stfs_cluster_t new_first = 0u;
    uint32_t new_count = 0u;
    uint32_t new_chain_blocks = 0u;      /* > 0 ⇒ 需要失败时回收新链 */

    /*
     * ★ B2 步骤 5-α：成员档（map_version = PACK）时父目录载荷的**局部副本**。
     *   为什么必须有：成员档的旧内容由 file_reader_init_pack() 读，而它把**整个 pack**
     *   装进 ctx->obj_scratch —— 而 pbuf 通常**就是** obj_scratch（父目录属性记录住那儿）
     *   ⇒ 不先搬走，下面要提交的"目录块"就会是 pack 镜像 ✗（目录损坏，而且**静默**）。
     *   尺寸：本缓冲装的是**父目录块的载荷**，与"本文件的 2048 B 对象载荷"是两码事 ⇒ 必须按
     *   **目录块**的上限 STFS_META_DIR_CAP_BYTES(4088) 定尺寸。
     *   ★ 曾按 STFS_META_FILE_PAYLOAD_BYTES(2048) 定尺寸 ⇒ 4088 B 的目录载荷一进门就被下面那条
     *   "越界 ⇒ 不猜着拷"的判据**如实**拒（症状：**每一个**成员档的写/截断都返回 CORRUPT，而
     *   非成员档完全正常）。这不是判据错——是缓冲认错了对象；判据只增不减，那条**照旧留着**。
     */

    stfs_status_t rc;
    /* R1 v2：位置映射（独立映射块 ✓）
     * ★ B1（段表链化）：本缓冲接收 `file_chain_write` 交回的**整条**段表（可 >128 段）⇒
     *   按上游段数上界 `FILE_CHAIN_MAX_SEGS` 定尺寸，**不能**再按单分片容量
     *   `STFS_META_MAP_MAX_RUNS`(128) 定尺寸（否则 >128 段时越界写 ✗）。 */

    uint32_t map_nseg = 0u;                /* 合并后的物理段数（写进映射块的那份） */
    uint32_t raw_nseg = 0u;                /* `file_chain_write` 交回的**原始**段数（回收用它） */
    stfs_cluster_t map_blk = 0u;           /* 本次新分配的映射**链首**块（0 = 无） */
    uint32_t applied = 0u;                 /* R1b：纯追加快路是否接管（0 = 原路回退） */

    /*
     * ★ B2 步骤 5-α：成员档的父目录载荷**先搬到局部缓冲**（理由见上面 dbuf 的声明处）。
     *   放在快路之前：快路在成员档上必然回退（file_head_is_v2() 为 0 ⇒ applied = 0），但
     *   "先搬再判"让后面每一条分支看到的 pbuf 都是**安全**的那一份（少一个会忘的次序）。
     */
    if (old_head->map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK) {
        if (plen > (uint32_t)sizeof(ws->dbuf)) {
            STFS_RET_CORRUPT();   /* 调用方报的载荷长度越界 ⇒ 不猜着拷 */
        }
        (void)memcpy(ws->dbuf, pbuf, (size_t)plen);
        pbuf = ws->dbuf;
    }
    /*
     * ★ R1b：先试**纯追加快路**（只读探测 → 只写增量）。
     *   放在 `file_reader_init` **之前**：快路不需要旧内容的顺序读游标（少一次块头读，也少一次
     *   "为了重排而读旧内容"的开销）✓；applied == 0 ⇒ 不适用/不可用 ⇒ 原路回退整链重排 ✓。
     */
#ifdef STFS_META_TRACE_CORRUPT
    (void)fprintf(stderr,
                  "[DISPATCH] try-fast write_off=%llu old_size=%llu len=%llu new_size=%llu kind=%u first_blk=%u v2=%u\n",
                  (unsigned long long)write_off, (unsigned long long)old_size,
                  (unsigned long long)write_len, (unsigned long long)new_size,
                  (unsigned)old_head->block_kind, (unsigned)old_head->first_blk,
                  (unsigned)file_head_is_v2(old_head));
#endif
    stfs_debug_site = "try-fast";   /* 装置取证：先标出“调用点走到了”，快路内部会再改写它 */
    rc = file_append_fast(volume, slot, new_size, old_size, write_off, write_base, write_len,
                          old_head, pbuf, plen, dh, chunk_subj, at, &applied);
#ifdef STFS_META_TRACE_CORRUPT
    (void)fprintf(stderr, "[DISPATCH] fast-rc rc=%d applied=%u\n", (int)rc, (unsigned)applied);
#endif
    if (applied != 0u) {
        return rc;
    }
    /*
     * ★ 三分法（维护者 2026-11-13 裁定）：applied == 0 **不许**吞掉真失败。
     *
     *   ① rc == STFS_OK          ⇒ 良性「快路不适用」⇒ 走下面的整链重排（语义不变）；
     *   ② rc == STFS_ERR_NO_SPACE ⇒ 资源不足 ⇒ 退让，同样走重排（它会如实 NO_SPACE 或成功）；
     *   ③ 其它（CORRUPT / INTEGRITY_UNCERTAIN / …）⇒ **原样上浮，禁止 fallback**。
     *
     * 为什么必须有 ③：今天一整天「快路每轮判 CORRUPT → 被当成不适用 → 换路重写 → 看起来成功」
     *   正是这一行造成的（一个真实的数据不一致被静默降级成"换个路径再试"）。
     *   而换路会写出**另一份数据**，盘上到底哪份是真的没人知道 —— 这比"写失败"严重得多。
     */
    /*
     * 良性退让**白名单**（维护者 2026-11-13 裁定，替代"除 NO_SPACE 外全上浮"）：
     *   · 资源 / 适用性类 ⇒ **换个路径就能做、语义不变**：OK / NO_SPACE / BUFFER_TOO_SMALL
     *     （BUFFER_TOO_SMALL = 工作区或 staging 不够；回退路径不需要 staging，能写成 ⇒ 该退让）；
     *   · 数据事实类 ⇒ **换路只会写出第二份真相**：CORRUPT / INTEGRITY_UNCERTAIN ⇒ 必须上浮；
     *   · 未知错误 ⇒ fail-closed 上浮（方向正确的兜底）。
     */
    if (rc != STFS_OK && rc != STFS_ERR_NO_SPACE && rc != STFS_ERR_BUFFER_TOO_SMALL) {
        return rc;
    }
    /* 旧内容读取：**唯一**分派点（成员档按 pack 行表定位；其余形制等价于原 file_reader_init） */
    rc = file_reader_init_any(ctx, old_payload, old_payload_len, old_head,
                             (uint64_t)slot->subject.a, &ws->rd);
    if (rc != STFS_OK) {
        return rc;
    }
    if (new_size <= (uint64_t)STFS_META_FILE_PAYLOAD_DATA_BYTES) {
        /* ---- 布局 A：载荷内（§5.14.1 第 1 条，`first_blk` 保留为 0）---- */
        uint64_t lim = (old_size < new_size) ? old_size : new_size;
        uint64_t p = 0u;

        while (p < lim) {
            uint8_t chunk[512];
            uint32_t take = (uint32_t)((lim - p > (uint64_t)sizeof(chunk))
                                           ? (uint64_t)sizeof(chunk)
                                           : (lim - p));
            rc = file_reader_read(&ws->rd, p, take, chunk);
            if (rc != STFS_OK) {
                return rc;
            }
            memcpy(old_payload + STFS_META_FILEHEAD_BYTES + STFS_META_FILE_BLOCKHEAD_BYTES +
                            (size_t)p, chunk, (size_t)take);
            p += (uint64_t)take;
        }
        if (new_size > lim) {
            memset(old_payload + STFS_META_FILEHEAD_BYTES + STFS_META_FILE_BLOCKHEAD_BYTES +
                            (size_t)lim, 0, (size_t)(new_size - lim));
        }
        if (write_len > 0u) {
            memcpy(old_payload + STFS_META_FILEHEAD_BYTES + STFS_META_FILE_BLOCKHEAD_BYTES +
                            (size_t)write_off, write_base, (size_t)write_len);
        }
        if (stfs_meta_filehead_init(old_payload, STFS_META_FILE_PAYLOAD_BYTES) == 0u) {
            return STFS_ERR_NO_SPACE;
        }
        if (new_size == 0u) {
            filehead_put_fields(old_payload, 0u, 0u, 0u, 0u);
            file_blockhead_put(old_payload + STFS_META_FILEHEAD_BYTES, FILE_BH_V1, 0u, 0u, 0u);
            new_alloc = 0u;
            new_reserved = 0u;
        } else {
            filehead_put_fields(old_payload, 0u, 1u, 0u, 1u);
            file_blockhead_put(old_payload + STFS_META_FILEHEAD_BYTES, FILE_BH_V1, 0u,
                               (uint32_t)new_size, STFS_META_FILE_BLOCK_FLAG_LAST);
            new_alloc = (uint64_t)STFS_META_FILE_PAYLOAD_BYTES;
            new_reserved = (uint64_t)STFS_META_FILE_PAYLOAD_DATA_BYTES - new_size;
        }
        new_payload = old_payload;
        new_payload_len = STFS_META_FILE_PAYLOAD_BYTES;
        new_first = 0u;
        new_count = (new_size == 0u) ? 0u : 1u;
    } else {
        /* ---- 布局 B：独立簇数据块 + **独立映射块**（§5.14.1 第 2 条：`first_blk` 生效）----
         *
         * 分配策略按开发包追加要求「**物理连续性优先**」：`file_chain_write` 第一步就一次性
         * 申请 `nblocks` 个**连续**簇；只有整体失败才退化成"尽量少且尽量大"的连续段。
         * 本函数不再自己逐簇申请（旧实现是 nblocks 次 `alloc_clusters(1)` ⇒ 空卷上也只是
         * "碰巧连续"，且给分配器留下无法合并碎片的形态）。
         *
         * ★ T12：`file_chain_write` 写出的块头**已经是 v2 布局**（没有 next）⇒ 映射块不再是
         *   "能写就写、写不了就退回 v1 链"的可选项，而是**必须写出来**：v2 没有链，映射是块序的
         *   **唯一**来源。所以这里把"映射写不出来"一律当**失败**处理（回收新链 + 如实上浮），
         *   绝不返回"头说 v1、块却无链"的卷（那是**半 v2** ✗，设计 §3 明令禁止），
         *   也绝不把这条链当 v1 链留着（它的块头里根本没有 next ✗）。
         */
        rc = file_chain_write(ctx, new_size, write_off, write_base, write_len, old_size, &ws->rd,
                              &new_first, &new_chain_blocks, ws->map_segs, &map_nseg);
        if (rc != STFS_OK) {
            return rc;   /* `file_chain_write` 已把自己申请过的簇全部归还 */
        }
        /*
         * 段表的**原始**份数（下面的邻接合并会改写 `map_nseg`）：失败回收必须按**原始段表**释放，
         * 否则会漏掉被合并掉的那些段（= 泄漏 ✗）。
         */
        raw_nseg = map_nseg;
        if (stfs_meta_filehead_init(fhbuf, (uint32_t)sizeof(fhbuf)) == 0u) {
            file_chain_release_segs(ctx, ws->map_segs, raw_nseg);
            return STFS_ERR_NO_SPACE;
        }
        filehead_put_fields(fhbuf, (uint32_t)STFS_META_FILE_FLAG_LARGE, 1u, new_first,
                            new_chain_blocks);
        new_payload = fhbuf;
        new_payload_len = STFS_META_FILEHEAD_BYTES;   /* ★ 头 40 B（B8 放宽后）✓ */
        /*
         * ★ R1 v2 步 2：把**位置映射**写进**独立簇**（自己的位置类型 ✓，P1）。
         *   顺序：先写这个"没人引用"的新块 ✓ ⇒ 提交时头里的指针才生效 ✓。
         *   T12：这一段是**必经之路**（不再有 `if (map_nseg > 0u)` 的"写不了就算"的可选性）——
         *   任何一步失败 ⇒ 回收新链 + 如实上浮（不返回半 v2 ✗）。
         */
        {
            /* ★ B1（段表链化）：镜像**整条**段表（`map_segs`，可 >128 段）并交给
             *   `file_map_chain_emit` 切片串链 ⇒ 按上游段数上界定尺寸（非单分片容量）。 */


            uint32_t mi;
            stfs_cluster_t mblk = 0u;
            stfs_status_t mrc;

            /*
             * ★ 修正（闸门证据：40 包 contig 用例 ⇒ extents 返回失败）：
             *   映射必须描述**位置**（物理邻接）✓，而不是**申请历史** ✗ ——
             *   退化分配会产生多段申请，但它们在物理上可能**紧邻** ⇒ 必须按邻接**合并** ✓，
             *   否则映射段数（2）≠ 链的物理段数（1）⇒ 交叉校验误判 CORRUPT ✗。
             *   这正是 P1：**位置为权威** ✓（不是"谁申请过什么"）。
             */
            /* （诊断在 merge 之后写：此处 map_nseg 尚未计算，写 0 会误导） */
            /* ★P0 内存安全（现场：256 MB putfile ⇒ 0xC0000005）：map_nseg 可 > FILE_CHAIN_MAX_SEGS(256)，
             *   旧代码直接写 ws->mfirst[mi] ⇒ **栈上越界写**。这里按实际段数改用堆数组（超上限如实拒）。 */
            {
                stfs_cluster_t *mf = ws->mfirst;
                uint32_t *ml = ws->mlen;
                stfs_cluster_t *df = NULL;
                uint32_t *dl = NULL;

                if (map_nseg > (uint32_t)FILE_CHAIN_MAX_SEGS ||
                    (stfs_debug_force_arena != 0 && map_nseg > 2u)) {
                    uint32_t wmark = ctx->work_used;
                    size_t need;

                    if (map_nseg > (1u << 20)) {   /* 1M 段上限：超过 ⇒ 如实 NO_SPACE，不赌 */
                        file_chain_release_segs(ctx, ws->map_segs, raw_nseg);
                        return STFS_ERR_NO_SPACE;
                    }
                    /* 40 包是 freestanding：不引 libc malloc，改用**既有 work arena**
                     * （stfs_meta_work_acquire，与 seek 同一条纪律）。 */
                    need = (size_t)map_nseg * (sizeof(stfs_cluster_t) + sizeof(uint32_t));
                    df = (stfs_cluster_t *)stfs_meta_work_acquire(ctx, (uint32_t)need);
                    if (df == NULL) {
                        file_chain_release_segs(ctx, ws->map_segs, raw_nseg);
                        return STFS_ERR_NO_SPACE;
                    }
                    dl = (uint32_t *)(df + map_nseg);
                    mf = df; ml = dl;
                    for (mi = 0u; mi < map_nseg; mi++) {
                        mf[mi] = ws->map_segs[mi].first;
                        ml[mi] = ws->map_segs[mi].count;
                    }
                    map_nseg = stfs_meta_map_merge_adjacent(mf, ml, map_nseg);
                    stfs_debug_mapseg_n = (unsigned)map_nseg;
                    stfs_debug_mapseg_branch = 1u;
                    stfs_debug_site = "map-emit";
                mrc = file_map_chain_emit(ctx, mf, ml, map_nseg, &mblk);
                    ctx->work_used = wmark;
                    if (mrc != STFS_OK) {
                        file_chain_release_segs(ctx, ws->map_segs, raw_nseg);
                        return mrc;
                    }
                } else {
                    for (mi = 0u; mi < map_nseg; mi++) {
                        mf[mi] = ws->map_segs[mi].first;
                        ml[mi] = ws->map_segs[mi].count;
                    }
                    map_nseg = stfs_meta_map_merge_adjacent(mf, ml, map_nseg);
                    stfs_debug_mapseg_n = (unsigned)map_nseg;
                    stfs_debug_mapseg_branch = 0u;
                    mrc = file_map_chain_emit(ctx, mf, ml, map_nseg, &mblk);
                    if (mrc != STFS_OK) {
                        file_chain_release_segs(ctx, ws->map_segs, raw_nseg);
                        return mrc;
                    }
                }
            }
            /*
             * ★ B1（段表链化）：**整链发射**（写侧唯一实现 `file_map_chain_emit`）——
             *   段数 ≤ 128 ⇒ **恰好 1 个**映射块（`LAST / next=0 / shard_index=0 / runs_before=0`，
             *   不回归多块 ✓）；段数 > 128 ⇒ 按 128 切片串链 ✓。
             *   这里**不再**有"段数超出 `STFS_META_MAP_MAX_RUNS` ⇒ 描述不了这条链 ⇒ `NO_SPACE`"
             *   那堵墙 —— 链化后 128 只是**切片粒度**，不是容量上限（设计§4/§7）。
             *   CoW：发射**一律写新块**，旧链一个字节都不碰（旧链的释放在下面**提交成功之后**）。
             *   错误码（设计§8）：块耗尽 / 链写不下去 ⇒ `NO_SPACE`；链结构不成立 ⇒ `CORRUPT`；
             *   发射失败时它已把片块**全部**归还 ⇒ 这里只需回收新数据链，**绝不**返回半份映射 ✓。
             *   （发射已在上面的内存安全块里完成：按实际段数用堆数组，不再有 256 段栈越界。）
             */
            map_blk = mblk;
            file_wr_u64(fhbuf + STFS_META_FILE_OFF_MAP_BLK, map_blk);
            file_wr_u32(fhbuf + STFS_META_FILE_OFF_MAP_VERSION,
                        (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK);
        }
        new_count = new_chain_blocks;
        new_alloc = (uint64_t)new_chain_blocks * (uint64_t)ctx->ledger.cluster_size;
        new_reserved = 0u;                    /* 预留分档归包 70；本层不假装有预留 */
    }
    (void)new_count;

    /* 属性记录（权威）与数据**同一事务**提交（审计 §5.14.1 第 3 条）。 */
    at->size_bytes = new_size;
    at->alloc_bytes = new_alloc;
    at->reserved_bytes = new_reserved;
    at->modified_ns = stfs_meta_now_ns(ctx);
    rc = stfs_meta_attrs_area_put(pbuf + dh->attrs_off, dh->attrs_cap, slot->attrs_slot, at);
    if (rc != STFS_OK) {
        if (new_chain_blocks != 0u) {
            if (map_blk != 0u) {
                /* 只归还片块（`free_runs = 0`：新数据簇由下一行按原始段表归还 ✓） */
                file_map_chain_release(ctx, map_blk, (uint64_t)new_chain_blocks, 0u);
                map_blk = 0u;
            }
            file_chain_release_segs(ctx, ws->map_segs, raw_nseg);
        }
        return rc;
    }
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, chunk_subj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)chunk_subj->a, 0u, 0u, pbuf, plen);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &slot->subject, (uint32_t)STFS_META_OBJ_FILE,
                                       (uint64_t)slot->subject.a, 0u, 0u, new_payload,
                                       new_payload_len);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        if (new_chain_blocks != 0u) {
            /* 未提交 ⇒ 新链与它刚写的映射**链**都无人引用，原地回收（零可见状态改变） */
            if (map_blk != 0u) {
                /* 只归还片块（`free_runs = 0`：新数据簇由下一行按原始段表归还 ✓） */
                file_map_chain_release(ctx, map_blk, (uint64_t)new_chain_blocks, 0u);
                map_blk = 0u;
            }
            file_chain_release_segs(ctx, ws->map_segs, raw_nseg);
        }
        return rc;
    }
    /*
     * 提交成功 ⇒ 旧版本簇才可释放（开发包 70 §7.2：**偏移/指针更新必须先于旧块释放**）。
     * 载荷内布局没有独立簇，旧链入口为 0 时无需回收。
     *
     * 批 R1-v1退役：旧版本只可能是**位置映射**（v1 链卷已在头闸门被 `NOT_SUPPORTED` 拒掉）
     *   ⇒ 按旧映射释放（数据块 + 旧映射块）是唯一路径，不再有"按旧链释放"的分支 ✓。
     * ★ B1（段表链化）：旧映射是**分片链** ⇒ 走链释放（`file_map_release` → 单一推导点），
     *   整链的**每一个**片块都在这里（提交成功之后）才归还 ✓。
     */
    if (old_head->map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK) {
        /*
         * ★ B2 步骤 5-α：成员档的"旧版本"是**它所在的那个 pack**，不是它自己的链
         *   （成员档 map_blk == 0 ⇒ 下面那条按映射释放本来就是个空动作）；这里**明确**跳过，
         *   而不是"恰好没释放"：pack 里此刻还有**别的**成员在用（本函数只把当前这个文件迁走）
         *   ⇒ 释放整包 = 邻居数据丢失 ✗。整包的归还在"撤出后重建"之后统一处理（步骤 5-γ
         *   的冷却闸门；5-α 只留挂点，一个簇都不还）。
         */
    } else if (old_head->first_blk != 0u) {
        file_map_release(ctx, old_head->map_blk, (uint64_t)old_head->block_count);
    }
    return STFS_OK;
}


/* ==========================================================================
 * ★ B2（小文件合并）· 步骤 5-α：**成员撤出后的整包重建**（相 A 新包 + 相 B 换引用 / 解散 / 死包）
 *
 * 场景：某个成员刚被"迁出"（写/截断 ⇒ 它自己的新链 + map_version = BLOCK 的新头**已提交**）。
 *   此刻它原来所在的 pack 里，那一行数据**不再被任何头引用**（该行成为惰性槽），但包里的其余成员
 *   仍然靠自己的头指向这个 pack ⇒ 整包**必须继续有效**，且行表要重新收紧。
 *
 * 为什么是"整包重建"而不是"就地划掉一行"（提案 §17.3 的裁定）：
 *   · 行区判据要求**紧密前段**（[0, count) 全是在用行、[count, cap) 全 0）⇒ 抽掉一行就必须把
 *     后面的行往前挪、槽区数据跟着挪 —— 那就是"重写整包"，不是"划掉一行"；
 *   · 槽区自第 1 簇起**紧排**（G = 0）⇒ 空洞天然被下一次重建吃掉，**不需要**任何空隙扫描/
 *     碎片整理路径（提案 §17.4：不做第二套空隙扫描）；
 *   · 重建走的是**同一个**组装器 stfs_meta_pack_image_build()（与收纳相 A 同一处排槽/编行）
 *     ⇒ 不存在第二套"怎么把成员放进包"的实现。
 *
 * 顺序纪律（与收纳逐条同构，理由同）：
 *   ① 判据先于字节：先**整包**校验旧 pack（stfs_meta_pack_load()），再逐行核"这一行还算不算
 *      本包成员"（主体在 + 头仍指向本包 + 行/头块数一致），任何一处不符 ⇒ 红，绝不猜；
 *   ② 先申请、后写：新包在"尚无任何成员引用"时写完（失败 ⇒ 直释放，零可见状态改变）；
 *   ③ 先提交、后回收：每个活成员**一个事务**换头（提交成功才算换过；失败 ⇒ 中止 + 如实上浮，
 *      旧包一个字节都没动 ⇒ 全员仍指向旧包，包仍是完整可读的）；
 *   ④ 活成员**全部**离开之后，旧包才可归还 —— 本步（5-α）**一个簇都不还**（见文末挂点）。
 *
 * 三种收尾（活成员数 k）：
 *   · k >= 2：相 A 建新包 + 相 B 逐个换引用（M >= 2 是**每个 pack 的容量判据** ⇒ 新包合法）；
 *   · k == 1：**解散** —— 最后一名成员迁到属于自己的独立布局（file_data_relayout()，与写路径
 *     逐字相同的那条路径）⇒ 不留下"1 人包"（组装器根本造不出 n < 2 的包，留着它就是留一个
 *     **造不出来的状态**；而且它的下一次写还会再走一遍同样的路）；
 *   · k == 0：整包成为**死包**（行表仍是完好的旧快照）⇒ 归还留给 5-γ 的冷却闸门。
 * ========================================================================== */

/** 重建用的填充上下文：数据来源是**已整包校验过**的旧镜像（不再逐成员读盘）。 */
typedef struct file_pack_reimage_ctx {
    const uint8_t                *image;   /* 旧 pack 的**对象镜像**（住在 obj_scratch） */
    const stfs_meta_table_head_t *th;      /* 旧包的容器头：行数 count 是权威 */
    uint32_t                      payload_bytes;
} file_pack_reimage_ctx_t;

/**
 * 重建的填充回调：**从旧镜像**按行取该成员的整份数据（恰好 data_len 字节）。
 *
 * 与收纳的回调（file_pack_fill_member）共用同一份纪律，只有数据来源不同：
 *   · 这里的数据**已经在内存里**，且刚被 stfs_meta_pack_load() 整包核过（对象头 CRC + 行 CRC +
 *     槽区间 + 残余全 0）⇒ 再逐成员读一遍盘是**多余**的（也是把位置真相解释第二遍）；
 *   · 行定位仍走**唯一**的 stfs_meta_pack_locate_in_rows()，坐标仍走**唯一**的
 *     file_pack_member_span() ⇒ 读侧不新增第二套定位/折算。
 * 交叉校验：查无此人 ⇒ 原样上浮（组装器不得凭空发明成员）；行 data_len ≠ 组装器要的长度 ⇒
 *   CORRUPT（长度权威只有一份：行 data_len；两处对不上说明组装器与行表已经漂移 ✗）。
 */
static stfs_status_t file_pack_fill_from_image(void *user, const stfs_subject_t *subject,
                                              uint32_t data_len, uint8_t *dst)
{
    const file_pack_reimage_ctx_t *fc = (const file_pack_reimage_ctx_t *)user;
    stfs_meta_pack_row_t row;
    uint64_t             off = 0u;
    stfs_status_t        rc;

    if (fc == NULL || subject == NULL || dst == NULL || data_len == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_pack_locate_in_rows(fc->image + STFS_META_PACK_ROW0_OFF, fc->th->count,
                                       fc->payload_bytes, subject->a, &row);
    if (rc != STFS_OK) {
        return rc;
    }
    if (row.data_len != data_len) {
        STFS_RET_CORRUPT();
    }
    rc = file_pack_member_span(fc->payload_bytes, row.slot_off, row.data_len, &off);
    if (rc != STFS_OK) {
        return rc;
    }
    (void)memcpy(dst, fc->image + off, (size_t)data_len);
    return STFS_OK;
}

/**
 * 在目录（**沿整条块链**）里按**主体**找条目的属性槽号。
 *
 * 为什么需要它：成员"解散"要改**属性记录**（alloc_bytes 重新记账），而属性记录只能用
 *   (主体, 属性槽) 两键定位（槽号只在块内唯一 —— file_attr_load() 的入参形状）。换版路径
 *   （相 B）不需要它：相 B 只改文件对象、不碰目录块。
 * 走法：与 stfs_meta_pack_absorb() 的枚举面**同一形状**（dir_load_chunk() + dirview_next()，
 *   链指针 reserved0 严格递增防环、防呆上限同目录层口径）—— 这是同一条"怎么走目录"的知识的
 *   第二次使用，不是第二套规则：本函数只做"找槽号"，不改任何字节、不当结构判据的裁判。
 * 找不到 ⇒ NOT_FOUND（条目已不在 ⇒ 调用方据此如实失败）。
 */
static stfs_status_t file_pack_find_attrs_slot(stfs_handle_t volume,
                                               const stfs_subject_t *dir_subject,
                                               const stfs_subject_t *entry_subject,
                                               uint32_t *out_slot, uint8_t *cbuf)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint64_t             sanity;
    uint32_t             chunk = 0u, chunks = 0u;
    stfs_status_t        rc;

    if (ctx == NULL || dir_subject == NULL || entry_subject == NULL || out_slot == NULL ||
        cbuf == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    sanity = (uint64_t)ctx->storage.cluster_count;
    if (sanity == 0u) {
        sanity = (uint64_t)0xFFFFFFFFu;
    }
    for (;;) {
        stfs_meta_dir_head_t dh;
        stfs_meta_dirview_t  dv;
        stfs_subject_t       cs;
        uint32_t             gotc = 0u, cur = 0u;

        if ((uint64_t)chunks >= sanity) {
            STFS_RET_CORRUPT();
        }
        chunks += 1u;
        rc = stfs_meta_dir_load_chunk(volume, dir_subject, chunk, cbuf, &dh, &cs, &gotc);
        if (rc != STFS_OK) {
            return rc;
        }
        (void)cs;
        (void)gotc;
        rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(cbuf), dh.entry_bytes,
                                    dh.entry_cap);
        if (rc != STFS_OK) {
            return rc;
        }
        for (;;) {
            stfs_meta_dirent_t e;

            rc = stfs_meta_dirview_next(&dv, &cur, &e);
            if (rc == STFS_ERR_NOT_FOUND) {
                break;
            }
            if (rc != STFS_OK) {
                return rc;
            }
            if (e.subject.kind == entry_subject->kind && e.subject.a == entry_subject->a &&
                e.subject.b == entry_subject->b) {
                *out_slot = e.attrs_slot;
                return STFS_OK;
            }
        }
        if (dh.reserved0 == 0u) {
            break;
        }
        if (dh.reserved0 <= chunk) {
            STFS_RET_CORRUPT();
        }
        chunk = dh.reserved0;
    }
    return STFS_ERR_NOT_FOUND;
}

/**
 * **解散**：把"撤出后只剩一名成员"的 pack 的最后一名成员迁到它**自己**的独立布局。
 *
 * 走的是与写/截断路径**逐字相同**的重建：file_data_relayout()（旧内容 → 独立映射的 v2 块链 →
 *   与属性记录**同一事务**提交 ⇒ 新头 map_version = BLOCK、map_blk != 0，属性记录按独占簇重新
 *   记账）。为什么不经"另立一条迁移路径"：本步要证的就是"成员撤出 = 走普通重建路径"，多一条路
 *   就多一个会漂移的实现（提案 §17.4）。
 * 本函数**不**碰旧包：它此刻已经没有任何活成员（成了死包）⇒ 归还留给 5-γ 的挂点。
 */
typedef struct file_pack_dissolve_member_work {
    uint8_t cbuf[STFS_META_DIR_CAP_BYTES];
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
} file_pack_dissolve_member_work_t;

static stfs_status_t file_pack_dissolve_member_impl(stfs_handle_t volume,
                                              const stfs_subject_t *dir_subject,
                                              const stfs_subject_t *file_subject,
                                              uint32_t data_len, stfs_cluster_t old_pack, file_pack_dissolve_member_work_t *ws);

static stfs_status_t file_pack_dissolve_member(stfs_handle_t volume,
                                              const stfs_subject_t *dir_subject,
                                              const stfs_subject_t *file_subject,
                                              uint32_t data_len, stfs_cluster_t old_pack)
{
    stfs_meta_context_t *work_ctx;
    file_pack_dissolve_member_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_pack_dissolve_member_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_pack_dissolve_member_impl(volume, dir_subject, file_subject, data_len, old_pack, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_pack_dissolve_member_impl(stfs_handle_t volume,
                                              const stfs_subject_t *dir_subject,
                                              const stfs_subject_t *file_subject,
                                              uint32_t data_len, stfs_cluster_t old_pack, file_pack_dissolve_member_work_t *ws)
{
    stfs_meta_handle_slot_t slot;
    stfs_meta_dirview_t     dv;
    stfs_meta_dir_head_t    dh;
    stfs_file_attrs_t       at;
    stfs_subject_t          chunk_subj;
    stfs_meta_file_head_t   fh;


    uint32_t                attrs_slot = 0u, gotf = 0u, pgot = 0u;
    stfs_gen_t              gen = 0u;
    stfs_status_t           rc;

    if (dir_subject == NULL || file_subject == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* ① 属性槽号：属性记录只能用 (主体, 属性槽) 两键定位 */
    rc = file_pack_find_attrs_slot(volume, dir_subject, file_subject, &attrs_slot, ws->cbuf);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ② 成员档**现读**：必须仍是"指向本包的成员档"（形制/首簇/映射块逐条对齐） */
    (void)memset(ws->fbuf, 0, sizeof(ws->fbuf));
    rc = stfs_meta_subject_read(volume, file_subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &gotf, &gen);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_filehead_validate(ws->fbuf, gotf, &fh);
    if (rc != STFS_OK) {
        return rc;
    }
    if (fh.map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_PACK || fh.map_blk != 0u ||
        fh.first_blk != old_pack) {
        STFS_RET_CORRUPT();   /* 自称本包成员却对不上 ⇒ 红（不换一个"看着像"的档来迁） */
    }
    /*
     * ③ 临时句柄槽：**只借它把三个键**（主体 / 父目录 / 属性槽）交给 file_attr_load()。
     *   绝不登记进句柄表（本调用结束即失效）—— 该函数只读 has_parent / parent / subject /
     *   attrs_slot 四项，是"句柄槽当参数包"的既有用法（与 mount/open 的登记无关）。
     */
    (void)memset(&slot, 0, sizeof(slot));
    slot.magic = (uint64_t)STFS_META_SLOT_MAGIC;
    slot.kind = (uint32_t)STFS_META_SLOT_FILE;
    slot.volume = volume;
    slot.subject = *file_subject;
    slot.parent = *dir_subject;
    slot.attrs_slot = attrs_slot;
    slot.has_parent = 1u;
    rc = file_attr_load(volume, &slot, &at, &dv, &dh, ws->cbuf, &pgot, &chunk_subj);
    if (rc != STFS_OK) {
        return rc;
    }
    if (at.size_bytes != (uint64_t)data_len) {
        STFS_RET_CORRUPT();   /* 属性尺寸 ≠ 包里的行长 ⇒ 两处权威已漂移（与读路径同一口气） */
    }
    if (at.alloc_bytes != 0u) {
        STFS_RET_CORRUPT();   /* 成员的数据由 pack 承载 ⇒ 独立簇占用必须是 0（§16.3 口径） */
    }
    /*
     * ④ 纯"重建"（不改尺寸、不覆盖任何字节）：与写路径同一条 file_data_relayout()。
     *   尺寸不变 ⇒ 内容一字不差地迁到它自己的新链上，属性记录随同一事务重记账 ✓。
     *   （旧包在这里同样**一个簇都不还**：它成了死包，归 5-γ。旧内容的读取由 relayout 内部的
     *   分派点走 pack 行表 ✓ —— 不传任何"已经是 pack 成员"的特权参数。）
     */
    rc = file_data_relayout(volume, &slot, at.size_bytes, at.size_bytes, 0u, NULL, 0u, ws->fbuf, gotf,
                            &fh, ws->cbuf, pgot, &dh, &chunk_subj, &at);
    return rc;
}

/**
 * **撤出后重建**（步骤 5-α 的执行体）：old_pack 里刚有一个成员撤出（它自己的新头已提交）。
 * 设计说明见本段开头（三种收尾 / 四条顺序纪律）。写入许可由调用方（写/截断入口）负责。
 *
 * @param dir_subject      撤出成员（以及其余成员）的**父目录**主体 —— 成员一律来自同一目录的条目
 * @param old_pack         撤出成员原来所在的 pack 首簇（来自它**旧**头里的 first_blk）
 * @param evicted_file_id  触发本次重建的那个成员身份（= 撤出者的 `subject.a`）；只用于把
 *                         归还请求**点名**给宿主（诊断 / 脚印归属），本函数不据此改任何判定
 */
typedef struct file_pack_after_evict_work {
    stfs_meta_pack_in_t live[FILE_PACK_ABSORB_MAX];
    stfs_meta_pack_row_t new_rows[FILE_PACK_ABSORB_MAX];
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
    uint8_t rowbuf[STFS_META_PACK_ROW0_OFF + STFS_META_PACK_ROW_BYTES * FILE_PACK_ABSORB_MAX];
} file_pack_after_evict_work_t;

static stfs_status_t file_pack_after_evict_impl(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                           stfs_cluster_t old_pack, uint64_t evicted_file_id, file_pack_after_evict_work_t *ws);

static stfs_status_t file_pack_after_evict(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                           stfs_cluster_t old_pack, uint64_t evicted_file_id)
{
    stfs_meta_context_t *work_ctx;
    file_pack_after_evict_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (file_pack_after_evict_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_pack_after_evict_impl(volume, dir_subject, old_pack, evicted_file_id, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t file_pack_after_evict_impl(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                           stfs_cluster_t old_pack, uint64_t evicted_file_id, file_pack_after_evict_work_t *ws)
{
    stfs_meta_context_t  *ctx = stfs_meta_ctx_of(volume);



    /*
     * ★ 行区快照（本函数的**必需**缓冲，不是优化）：枚举循环里每一次
     *   `stfs_meta_subject_read()`（以及它内部的 `stfs_meta_object_load()`）都会把
     *   **obj_scratch** 整个换成那个成员的对象 —— 而 `old_image` 正是 obj_scratch 的基址。
     *   若直接从 `old_image` 逐行解码，**第二行起**读到的就是上一个成员的对象字节
     *   （症状：`stfs_meta_pack_row_decode()` 如实报 CORRUPT ⇒ 整个重建在**枚举**阶段就红，
     *   且与"盘上的行坏不坏"完全无关 —— 这就是本批 5-α 第一版的那条红）。
     *   尺寸：行区 = `ROW0_OFF(120) + cap × 48`，且 `cap ≤ FILE_PACK_ABSORB_MAX(82)`
     *   （上面那条几何判据已把住）⇒ 上界 = 120 + 82 × 48 = 4056 ⇒ 定长 4056 B 足够。
     *   快照只覆盖**行表**（`[0, ROW0_OFF + cap×48)`）；成员**数据**仍走相 A 的那次
     *   **重新装载**（那次装载之后，函数内不再有对象读插进来 ⇒ 那份镜像一直是完整的）。
     */

    uint8_t              *image;
    const uint8_t        *old_image = NULL;
    stfs_meta_table_head_t th;
    file_pack_reimage_ctx_t fc;
    stfs_subject_t        acc[4];
    stfs_seq_t            seq = 0u;
    stfs_cluster_t        new_pack = 0u;
    uint64_t              space;
    uint32_t              live_n = 0u, rows_n = 0u, i, row_bytes;
    stfs_status_t         rc;

    if (ctx == NULL || dir_subject == NULL || old_pack == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (dir_subject->kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG) {
        return STFS_ERR_INVALID_ARG;   /* 成员来自目录条目 ⇒ 非目录主体必拒（同收纳器口径） */
    }
    /*
     * 新包的镜像必须有家（INV-2：**绝不能**住 obj_scratch —— 那里正要装**旧**包）：没有缓冲 ⇒
     * 如实 NOT_SUPPORTED。此时旧包一个引用都没动 ⇒ 状态不变，不是半成品（绝不用"就地改旧包"
     * 来应付"没有缓冲"：那才是真的会写坏）。
     */
    image = ctx->pack_scratch;
    space = STFS_META_PACK_SPACE_BYTES(ctx->payload_bytes);
    if (image == NULL || (uint64_t)ctx->pack_scratch_bytes < space) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (STFS_META_PACK_ROW_CAP(ctx->payload_bytes) > (uint32_t)FILE_PACK_ABSORB_MAX ||
        STFS_META_PACK_ROW_CAP(ctx->payload_bytes) < 2u) {
        return STFS_ERR_NOT_SUPPORTED;   /* 几何不在本步已证的范围内 ⇒ 如实拒（同收纳器口径） */
    }

    /* ---- ① 整包校验 + 逐行核"这一行还算不算本包成员" ------------------------------ */
    rc = stfs_meta_pack_load(ctx, old_pack, NULL, &old_image, &th);
    if (rc != STFS_OK) {
        return rc;                       /* 旧包任何一处坏 ⇒ 原样红（绝不"尽量重建"） */
    }
    /*
     * 行区**当场快照**（理由见 rowbuf 的声明处）：`cap ≤ 82` 由上面的几何判据保证 ⇒ 这个
     * 区间必落在 rowbuf 内；`th.count ≤ cap` 由容器判据保证 ⇒ 下面循环读到的每一行都来自
     * 这份快照，与"枚举过程中 obj_scratch 被换掉"彻底解耦。
     */
    row_bytes = (uint32_t)STFS_META_PACK_ROW0_OFF +
                STFS_META_PACK_ROW_CAP(ctx->payload_bytes) * STFS_META_PACK_ROW_BYTES;
    (void)memcpy(ws->rowbuf, old_image, (size_t)row_bytes);
    for (i = 0u; i < th.count; i++) {
        stfs_meta_pack_row_t  row;
        stfs_meta_file_head_t fh;
        stfs_subject_t        subject;
        stfs_gen_t            gen = 0u;
        uint32_t              gotf = 0u;

        rc = stfs_meta_pack_row_decode(ws->rowbuf + (uint64_t)STFS_META_PACK_ROW0_OFF +
                                           (size_t)i * STFS_META_PACK_ROW_BYTES,
                                       STFS_META_PACK_ROW_BYTES, &row);
        if (rc != STFS_OK) {
            return rc;
        }
        if ((row.flags & (uint32_t)STFS_META_PACK_ROW_FLAG_USED) == 0u) {
            STFS_RET_CORRUPT();     /* 容器判据已保证 count 之内全是在用行 ⇒ 越界即红 */
        }
        subject.kind = (uint32_t)STFS_SUBJECT_FILE;   /* 身份的唯一来源：行里的 file_id */
        subject.a = row.file_id;
        subject.b = 0u;
        (void)memset(ws->fbuf, 0, sizeof(ws->fbuf));
        rc = stfs_meta_subject_read(volume, &subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &gotf, &gen);
        if (rc == STFS_ERR_SUBJECT_UNKNOWN || rc == STFS_ERR_NOT_FOUND) {
            continue;                    /* 成员已不在（被删/被换）⇒ 这一行是**惰性槽**，跳过 */
        }
        if (rc != STFS_OK) {
            return rc;
        }
        rc = stfs_meta_filehead_validate(ws->fbuf, gotf, &fh);
        if (rc != STFS_OK) {
            return rc;
        }
        if (fh.map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_PACK || fh.map_blk != 0u ||
            fh.first_blk != old_pack) {
            continue;                    /* 已不属本包（撤出/换包/换形制）⇒ 纯惰性槽，跳过 */
        }
        if (row.blocks != fh.block_count) {
            STFS_RET_CORRUPT();     /* 行与成员档对"几块"各说各话 ⇒ 红（与读路径同一条） */
        }
        if (stfs_meta_pack_eligible(ctx->payload_bytes, row.data_len) == 0u) {
            STFS_RET_CORRUPT();     /* 行里的长度过不了资格判据 ⇒ 它本不该在包里 ⇒ 红 */
        }
        ws->live[live_n].subject = subject;
        ws->live[live_n].gen = (uint32_t)gen;   /* 行 gen 的来源：成员档**现读**报出的世代 */
        ws->live[live_n].data_len = row.data_len;
        live_n += 1u;
    }

    /* ---- ② 收尾：k >= 2 重建 / k == 1 解散 / k == 0 死包 ------------------------- */
    if (live_n >= 2u) {
        /*
         * 相 A：**重新装载**旧镜像（上面的逐成员对象读已经把它冲掉了）⇒ 组新包 ⇒ 判据自核 ⇒
         *   申请 32 连续簇 ⇒ 一次整对象写。填充数据全部来自这一份**同一**快照（下面第二遍装载
         *   的 th2），且组装器逐成员核 data_len ⇒ 不存在"读到一半盘上变了"的静默窗口。
         */
        stfs_meta_table_head_t th2;

        rc = stfs_meta_pack_load(ctx, old_pack, NULL, &old_image, &th2);
        if (rc != STFS_OK) {
            return rc;
        }
        if (th2.count != th.count) {
            return STFS_ERR_TXN_CONFLICT;  /* 两次装载之间行数变了 ⇒ 有人并发动了它 ⇒ 不猜 */
        }
        fc.image = old_image;
        fc.th = &th2;
        fc.payload_bytes = ctx->payload_bytes;
        rc = stfs_meta_pack_image_build(ctx->payload_bytes, ws->live, live_n, file_pack_fill_from_image,
                                        &fc, image, ctx->pack_scratch_bytes, ws->new_rows,
                                        (uint32_t)FILE_PACK_ABSORB_MAX, &rows_n);
        if (rc != STFS_OK) {
            return rc;                    /* 一个字节都没落盘（镜像与出参由本函数整份丢弃） */
        }
        if (rows_n != live_n) {
            STFS_RET_CORRUPT();      /* 行数与输入不符 ⇒ 组装器两遍漂移 */
        }
        {
            stfs_meta_object_head_t oh;

            (void)memcpy(&oh, image, sizeof(oh));
            rc = stfs_meta_pack_object_check(&oh, image, (uint32_t)space, ctx->payload_bytes, NULL);
            if (rc != STFS_OK) {
                return rc;                /* 组装结果过不了 pack 判据 ⇒ 绝不落盘 */
            }
        }
        rc = stfs_meta_alloc_clusters(ctx, (uint32_t)STFS_META_PACK_CLUSTERS,
                                      (uint32_t)STFS_ST_PURPOSE_NORMAL, &new_pack);
        if (rc != STFS_OK) {
            return rc;                    /* 没拿到簇 ⇒ 盘上零副作用 */
        }
        rc = stfs_meta_object_write_prepared(ctx, new_pack, (uint32_t)STFS_META_PACK_CLUSTERS,
                                             image);
        if (rc != STFS_OK) {
            (void)stfs_meta_object_free(ctx, new_pack, (uint32_t)STFS_META_PACK_CLUSTERS);
            return rc;                    /* 尚无成员引用它 ⇒ 直释放（同收纳相 A 的纪律） */
        }
        /*
         * 相 B：每个活成员**一个事务**换头。只换**文件对象**（一个主体 ⇒ 一个用户槽）：
         *   成员的数据仍住在 pack 里 ⇒ 属性记录应当且仍然 alloc_bytes = 0 ⇒ 目录块一个字节都不动
         *   （这也是为什么这里是 1 个用户槽而不是收纳相 B 的 2 个）。
         */
        for (i = 0u; i < live_n; i++) {
            stfs_meta_file_head_t fh2;
            stfs_gen_t            gen = 0u;
            stfs_txn_id_t         txn = 0u;
            uint32_t              gotf = 0u;

            (void)memset(ws->fbuf, 0, sizeof(ws->fbuf));
            rc = stfs_meta_subject_read(volume, &ws->live[i].subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf),
                                        &gotf, &gen);
            if (rc != STFS_OK) {
                return rc;                /* 现读失败（含已被删）⇒ 如实上浮：不改成员集合 */
            }
            if ((uint32_t)gen != ws->live[i].gen) {
                return STFS_ERR_TXN_CONFLICT;
            }
            rc = stfs_meta_filehead_validate(ws->fbuf, gotf, &fh2);
            if (rc != STFS_OK) {
                return rc;
            }
            if (fh2.map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_PACK ||
                fh2.map_blk != 0u || fh2.first_blk != old_pack) {
                return STFS_ERR_TXN_CONFLICT;   /* 枚举→换版之间它已不属本包 ⇒ 绝不改别人的头 */
            }
            filehead_put_fields(ws->fbuf, fh2.flags, 1u, new_pack, ws->new_rows[i].blocks);
            file_wr_u32(ws->fbuf + STFS_META_FILE_OFF_MAP_VERSION,
                        (uint32_t)STFS_META_FILE_MAP_VERSION_PACK);
            file_wr_u64(ws->fbuf + STFS_META_FILE_OFF_MAP_BLK, 0u);
            rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
            if (rc == STFS_OK) {
                rc = stfs_meta_txn_stage_write(volume, &ws->live[i].subject,
                                               (uint32_t)STFS_META_OBJ_FILE,
                                               (uint64_t)ws->live[i].subject.a, 0u, 0u, ws->fbuf, gotf);
            }
            if (rc == STFS_OK) {
                uint32_t ac = (uint32_t)(sizeof(acc) / sizeof(acc[0]));

                rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
                if (rc == STFS_OK &&
                    (ac != 1u || file_pack_acc_has(acc, ac, &ws->live[i].subject) == 0u)) {
                    rc = STFS_ERR_CORRUPT;  /* 提交回报的主体不是我以为的那一个 ⇒ 立刻红 */
                }
            }
            if (rc != STFS_OK) {
                (void)stfs_meta_txn_abort(volume, txn);
                return rc;                /* **不**回收新包：已换过头的成员正指着它 */
            }
        }
    } else if (live_n == 1u) {
        rc = file_pack_dissolve_member(volume, dir_subject, &ws->live[0].subject, ws->live[0].data_len,
                                       old_pack);
        if (rc != STFS_OK) {
            return rc;   /* 解散失败 ⇒ 1 人包仍在（结构合法、读得出来）⇒ 如实上浮，不留半成品 */
        }
    }
    /*
     * ★ 步骤 5-γ 挂点：到这里，**没有任何头再指向 old_pack**（相 B 全部换版 / 最后一名成员已解散 /
     *   本来就没有活成员）⇒ 整包（STFS_META_PACK_CLUSTERS = 32 簇）可以归还了——而且**只能走
     *   冷却面**（提案 §7：pack 的共享簇回收必须显式接 B10，**不许新增旁路**）：
     *   ① 通道 = 宿主回调 `host.release_cooled`；**未接线（NULL）⇒ 如实 NOT_SUPPORTED，
     *      一个簇都不放** —— 绝不静默改走 `stfs_meta_object_free()` 的直释放（那正是旁路）；
     *   ② 闸门比较**不在本层**：本层把调用方填在 `ctx->cooling_gate` 的政策**原样转交**，
     *      比较只有包 70 的 `stfs_cooling_gate_eval()` 一处（40 不发明阈值、不做第二份解读）；
     *   ③ "没冷透"（宿主回填 `reusable == 0`）**不是错误**：簇留在延迟释放里（状态可查、
     *      后续冷透再放），本函数如实返回 OK；宿主报错（含闸门入参非法的 BADARG）**原样上浮**。
     *   此刻旧包即使还没被归还，也仍是**行表完好、可被任何判据核**的死包：不是半成品，
     *   也不是悬空引用，只是空间还没还（这一条对崩溃窗口同样成立：死包 ⇒ 至多是一次泄漏）。
     */
    {
        uint8_t reusable = 0u;

        if (ctx->host.release_cooled == NULL) {
            return STFS_ERR_NOT_SUPPORTED;   /* 未接线：一个簇都不放（红，不是静默回收） */
        }
        rc = ctx->host.release_cooled(ctx->host.cookie, old_pack,
                                      (uint32_t)STFS_META_PACK_CLUSTERS, evicted_file_id,
                                      (uint32_t)STFS_META_RELEASE_KIND_DEAD_PACK,
                                      &ctx->cooling_gate, &reusable);
        if (rc != STFS_OK) {
            return rc;                       /* 失败时出参按契约**未被写** ⇒ 这里也不去读它 */
        }
        if (reusable > 1u) {
            STFS_RET_CORRUPT();         /* 宿主回填的不是布尔量 ⇒ 红（绝不猜它想说什么） */
        }
    }
    return STFS_OK;
}

typedef struct stfs_meta_file_truncate_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
} stfs_meta_file_truncate_work_t;

static stfs_status_t stfs_meta_file_truncate_impl(stfs_handle_t volume, stfs_handle_t handle, uint64_t size,
                                      stfs_subject_t *affected, uint32_t *affected_count, stfs_meta_file_truncate_work_t *ws);

static stfs_status_t file_truncate_impl(stfs_handle_t volume, stfs_handle_t handle, uint64_t size,
                                      stfs_subject_t *affected, uint32_t *affected_count);

/* 释放窗口：截断会**释放**簇，同样要写事务对象 ⇒ 与 rm/purge/sweep 同形包装。 */
stfs_status_t stfs_meta_file_truncate(stfs_handle_t volume, stfs_handle_t handle, uint64_t size,
                                      stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_context_t *wctx = stfs_meta_ctx_of(volume);
    uint32_t wmark;
    stfs_status_t rrc;

    if (wctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    wmark = wctx->release_op_depth;
    stfs_meta_release_enter(wctx);
    rrc = file_truncate_impl(volume, handle, size, affected, affected_count);
    stfs_meta_release_exit(wctx);
    if (wctx->release_op_depth != wmark) {
        return STFS_ERR_CORRUPT;
    }
    return rrc;
}

static stfs_status_t file_truncate_impl(stfs_handle_t volume, stfs_handle_t handle, uint64_t size,
                                      stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_context_t *work_ctx;
    stfs_meta_file_truncate_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (stfs_meta_file_truncate_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_file_truncate_impl(volume, handle, size, affected, affected_count, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t stfs_meta_file_truncate_impl(stfs_handle_t volume, stfs_handle_t handle, uint64_t size,
                                      stfs_subject_t *affected, uint32_t *affected_count, stfs_meta_file_truncate_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dirview_t dv;
    stfs_subject_t chunk_subj;   /* 条目所在块的主体（≠ 目录自身主体） */
    stfs_meta_dir_head_t dh;
    stfs_file_attrs_t at;
    stfs_meta_file_head_t fh;

    uint8_t *pbuf;
    uint32_t got = 0u;
    uint32_t pgot = 0u;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (slot->has_parent == 0u) {
        return STFS_ERR_NOT_SUPPORTED;      /* 未知父目录 ⇒ 无法改属性记录（不猜） */
    }
    pbuf = ctx->obj_scratch;
    /*
     * 顺序有讲究（`dir.c` 的实测教训：**任何一次再读对象都会冲掉 obj_scratch**）：
     * 旧文件载荷先读进**局部**缓冲 `fbuf`，**最后**才把父目录载荷读进 obj_scratch，
     * 否则属性记录会被随后的对象读覆盖 —— 症状就是提交后父目录载荷校验不过（-6）。
     */
    memset(ws->fbuf, 0, sizeof(ws->fbuf));
    rc = stfs_meta_subject_read(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, NULL);
    if (rc == STFS_ERR_NOT_FOUND) {
        if (stfs_meta_filehead_init(ws->fbuf, (uint32_t)sizeof(ws->fbuf)) == 0u) {
            return STFS_ERR_NO_SPACE;
        }
        memset(&fh, 0, sizeof(fh));
        fh.magic = STFS_META_FILE_MAGIC;
        fh.version = STFS_META_FILE_VERSION;
        got = STFS_META_FILEHEAD_BYTES;
    } else if (rc != STFS_OK) {
        return rc;
    } else {
        rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    /*
     * ★ B2 步骤 5-α：**成员档（map_version = PACK）的写/截断闸门已撤**（写侧与截断侧同一处替换）。
     *   撤闸门的依据不是"放宽判据"，而是**路径补齐**（提案 §17.3）：
     *     · 旧内容读取走 file_reader_init_any() ⇒ 成员档按 pack 行表定位（绝不把 pack 首簇当自己的链首）；
     *     · 旧版本释放在 file_data_relayout() 里对成员档**明确跳过**（pack 此刻仍被邻居成员引用）；
     *     · 新布局照旧走 file_chain_write()（独立映射的 v2 块链）⇒ 撤出的成员从此**自己**说自己的位置
     *       （map_version = BLOCK、map_blk != 0），它与属性记录在**同一事务**里提交、重新记账 ✓；
     *     · 撤出之后由 file_pack_after_evict() 重建整包（相 A 新包 + 相 B 逐个换引用 / 解散 / 死包）。
     *   仍有牙的拒（撤闸门**没有**让任何一条判据变松）：file_reader_init_pack() 对"缺件/带映射块"的
     *   CORRUPT、行与成员档对块数各说各话的 CORRUPT、头闸门 stfs_meta_filehead_validate() 对自相矛盾
     *   成员档的 CORRUPT 全部照旧 ✓。
     */
    rc = file_attr_load(volume, slot, &at, &dv, &dh, pbuf, &pgot, &chunk_subj);
    if (rc != STFS_OK) {
        return rc;
    }
    if (size == at.size_bytes) {
        /* 等值 ⇒ 真 no-op：不提交、如实报 affected_count = 0 */
        if (affected_count != NULL) {
            *affected_count = 0u;
        }
        return STFS_OK;
    }
    /*
     * 扩/缩都走同一条重新布局路径（§5.14.1 第 2 条）：
     * 缩 ⇒ 新布局只保留前 `size` 字节，旧簇在提交后释放；
     * 扩 ⇒ 新增部分补 0（写明语义，与 `file_write` 的空洞同一取向）。
     */
    rc = file_data_relayout(volume, slot, size, at.size_bytes, 0u, NULL, 0u, ws->fbuf, got, &fh, pbuf,
                            pgot, &dh, &chunk_subj, &at);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * ★ B2 步骤 5-α：**成员档撤出后的整包重建**（旧头是 PACK ⇒ 它的 first_blk 就是它所在的 pack 首簇）。
     *   次序：本文件的迁移**已经提交**（数据已经在它自己的新链上、新头也已生效 ✓）⇒ 现在才动 pack：
     *   相 A 建新包（此刻无人引用 ⇒ 失败可直释放）+ 相 B 逐个成员换引用（每个成员一个事务）。
     *   重建失败 ⇒ 旧包**仍然完全有效**（行一个没改、还能被任何判据核），错误如实上浮；
     *   已经提交的写入**不回滚**（那不是"半成品"：目标文件的新版本是完整可读的）。
     *   ★ 5-γ 追加：撤出与重建都提交之后，旧包**整段**经冷却面归还（见该函数的收尾段）——
     *   未接线或宿主拒绝时如实上浮；那时旧包仍是一个**无引用的完整死包**（不是悬空引用、
     *   不是半成品，只是空间还没还）。
     */
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK && fh.first_blk != 0u) {
        rc = file_pack_after_evict(volume, &slot->parent, fh.first_blk,
                                   (uint64_t)slot->subject.a);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (affected != NULL && affected_count != NULL) {
        affected[0] = slot->parent;
        *affected_count = 1u;
    } else if (affected_count != NULL) {
        *affected_count = 1u;
    }
    return STFS_OK;
}

typedef struct stfs_meta_file_write_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
} stfs_meta_file_write_work_t;

static stfs_status_t stfs_meta_file_write_impl(stfs_handle_t volume, const stfs_write_options_t *opts,
                                   stfs_write_result_t *out, stfs_meta_file_write_work_t *ws);

stfs_status_t stfs_meta_file_write(stfs_handle_t volume, const stfs_write_options_t *opts,
                                   stfs_write_result_t *out)
{
    stfs_meta_context_t *work_ctx;
    stfs_meta_file_write_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = work_ctx->work_used;
    ws = (stfs_meta_file_write_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_file_write_impl(volume, opts, out, ws);
    work_ctx->work_used = mark;
    return result;
}

static stfs_status_t stfs_meta_file_write_impl(stfs_handle_t volume, const stfs_write_options_t *opts,
                                   stfs_write_result_t *out, stfs_meta_file_write_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dirview_t dv;
    stfs_subject_t chunk_subj;   /* 条目所在块的主体（≠ 目录自身主体） */
    stfs_meta_dir_head_t dh;
    stfs_file_attrs_t at;
    stfs_meta_file_head_t fh;

    uint8_t *pbuf;
    uint64_t len;
    uint64_t new_size;
    uint64_t old_size;
    uint32_t got = 0u;
    uint32_t pgot = 0u;
    stfs_status_t rc;

#ifdef STFS_META_TRACE_CORRUPT
    /* ★ 入口打点（维护者 2026-11-13）：用来区分「没走到 write_impl」与「走到了但中途 return」。
     *   加在这里而不是更深处，是因为 file_data_relayout_impl 里的 [DISPATCH] 一直不打印 ——
     *   必须先证明这次写到底有没有进这个函数。仅 -D 下编译。 */
    (void)fprintf(stderr, "[WENTRY] off=%llu seg_off=%llu len=%llu segs=%u\n",
                  (unsigned long long)opts->offset,
                  (unsigned long long)opts->segments[0].offset,
                  (unsigned long long)opts->segments[0].length,
                  (unsigned)opts->segment_count);
#endif
    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    if (opts->mode != 0u) {
        return STFS_ERR_NOT_SUPPORTED;          /* 写模式未定义 ⇒ 不发明 */
    }
    if (opts->preallocate_bytes != 0u) {
        return STFS_ERR_NOT_SUPPORTED;          /* 不做预留分配 */
    }
    if (opts->segments == NULL || opts->segment_count == 0u || opts->base == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->segment_count != 1u) {
        /* 多段（分散缓冲）语义未定：v1 只支持单段，不发明 */
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->segments[0].offset != 0u) {
        return STFS_ERR_INVALID_ARG;            /* 同上 */
    }
    slot = stfs_meta_slot_of(opts->handle, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (slot->has_parent == 0u) {
        return STFS_ERR_NOT_SUPPORTED;          /* 无法写属性记录 */
    }
    len = opts->segments[0].length;
    /*
     * B8 统一放宽（2026-10-07）：单次写调用的字节数**不再有一条 4 GiB 的墙**。
     *   旧判据 `len > UINT32_MAX ⇒ INVALID_ARG`（B7 登记）打在**症状**上：真正的截断点是
     *   快路径把**剩余字节数**窄化成 u32（`file_append_fast()` 的 `rest`）⇒ 已就地改成 u64 ✓。
     *   放宽后**诚实登记新天花板**（不再是登记一笔猜测）：
     *     · 地址域（簇号）= u64 ⇒ 单块位置不再受 4 GiB 限制；
     *     · 计数域（簇数 / 字节长度）= u32（本批不加宽）⇒ 单文件**数据块数**上限 =
     *       头里 `block_count` 的 UINT32_MAX（4 KiB 簇下约 16 TiB）；超出由
     *       `file_chain_write()` 如实 `NO_SPACE` 拒；
     *     · 更早、更硬的约束仍是**卷剩余空间**（`NO_SPACE`，与本次放宽无关）。
     *   全程**不截断**：任何装不下都走"如实拒绝"，绝不静默绕回或丢字节。
     *   文件尺寸本身是 u64（`stfs_file_attrs_t::size_bytes`，`fs-api-design/stfs.h:1046`）✓。
     */
    if (opts->offset > UINT64_MAX - len) {
        return STFS_ERR_INVALID_ARG;            /* 偏移+长度回绕 ⇒ 拒，不静默绕回 */
    }
    if (ctx->obj_scratch == NULL || ctx->obj_scratch_bytes < STFS_META_FILE_PAYLOAD_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    /* 取旧文件载荷（**局部缓冲**：obj_scratch 稍后要装父目录载荷） */
    memset(ws->fbuf, 0, sizeof(ws->fbuf));
    rc = stfs_meta_subject_read(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, NULL);
    if (rc == STFS_ERR_NOT_FOUND || got == 0u) {
        /* 主体存在但没有对象（首次写）：按空文件头起步 */
        if (stfs_meta_filehead_init(ws->fbuf, (uint32_t)sizeof(ws->fbuf)) == 0u) {
            return STFS_ERR_NO_SPACE;
        }
        memset(&fh, 0, sizeof(fh));
        fh.magic = STFS_META_FILE_MAGIC;
        fh.version = STFS_META_FILE_VERSION;
        got = STFS_META_FILEHEAD_BYTES;
    } else if (rc != STFS_OK) {
        return rc;
    } else {
        rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    /*
     * ★ B2 步骤 5-α：**成员档（map_version = PACK）的写/截断闸门已撤**（写侧与截断侧同一处替换）。
     *   撤闸门的依据不是"放宽判据"，而是**路径补齐**（提案 §17.3）：
     *     · 旧内容读取走 file_reader_init_any() ⇒ 成员档按 pack 行表定位（绝不把 pack 首簇当自己的链首）；
     *     · 旧版本释放在 file_data_relayout() 里对成员档**明确跳过**（pack 此刻仍被邻居成员引用）；
     *     · 新布局照旧走 file_chain_write()（独立映射的 v2 块链）⇒ 撤出的成员从此**自己**说自己的位置
     *       （map_version = BLOCK、map_blk != 0），它与属性记录在**同一事务**里提交、重新记账 ✓；
     *     · 撤出之后由 file_pack_after_evict() 重建整包（相 A 新包 + 相 B 逐个换引用 / 解散 / 死包）。
     *   仍有牙的拒（撤闸门**没有**让任何一条判据变松）：file_reader_init_pack() 对"缺件/带映射块"的
     *   CORRUPT、行与成员档对块数各说各话的 CORRUPT、头闸门 stfs_meta_filehead_validate() 对自相矛盾
     *   成员档的 CORRUPT 全部照旧 ✓。
     */
    /* 读属性记录（父目录载荷进 obj_scratch） */
    pbuf = ctx->obj_scratch;
    rc = file_attr_load(volume, slot, &at, &dv, &dh, pbuf, &pgot, &chunk_subj);
    if (rc != STFS_OK) {
        return rc;
    }
    old_size = at.size_bytes;
    new_size = (opts->offset + len > old_size) ? (opts->offset + len) : old_size;
    rc = file_data_relayout(volume, slot, new_size, old_size, opts->offset, opts->base, len, ws->fbuf,
                            got, &fh, pbuf, pgot, &dh, &chunk_subj, &at);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * ★ B2 步骤 5-α：**成员档撤出后的整包重建**（旧头是 PACK ⇒ 它的 first_blk 就是它所在的 pack 首簇）。
     *   次序：本文件的迁移**已经提交**（数据已经在它自己的新链上、新头也已生效 ✓）⇒ 现在才动 pack：
     *   相 A 建新包（此刻无人引用 ⇒ 失败可直释放）+ 相 B 逐个成员换引用（每个成员一个事务）。
     *   重建失败 ⇒ 旧包**仍然完全有效**（行一个没改、还能被任何判据核），错误如实上浮；
     *   已经提交的写入**不回滚**（那不是"半成品"：目标文件的新版本是完整可读的）。
     *   ★ 5-γ 追加：撤出与重建都提交之后，旧包**整段**经冷却面归还（见该函数的收尾段）——
     *   未接线或宿主拒绝时如实上浮；那时旧包仍是一个**无引用的完整死包**（不是悬空引用、
     *   不是半成品，只是空间还没还）。
     */
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK && fh.first_blk != 0u) {
        rc = file_pack_after_evict(volume, &slot->parent, fh.first_blk,
                                   (uint64_t)slot->subject.a);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->migrated = 0u;                 /* 本批不做迁移（开发包 70 的三档增长归 70） */
    out->bytes_written = len;
    out->deferred_pending = 0u;
    out->new_subject = slot->subject;
    out->affected_count = 0u;           /* 无稳定存储可借用 ⇒ 如实报空，不给出悬垂指针 */
    out->reserved0 = 0u;
    out->affected = NULL;
    return STFS_OK;
}

/* Conservative capacity proof: the internal file call graph is acyclic; each of
 * these 16 frame types occurs at most once on a stack. Count ALL frames, not
 * only today's longest path, plus worst-case caller-base alignment padding.
 * External callbacks must not re-enter the same context (see meta.h INV-2).
 * x86_64 sum: 103528 B; longest audited path: write/truncate -> after_evict ->
 * dissolve -> relayout -> append -> map_load_all -> shard_read (49968 B).
 * Keep this list in sync with every stfs_meta_work_acquire site above. */
#define FILE_WORK_FRAME(t) ((sizeof(t) + 7u) & ~(size_t)7u)
STFS_STATIC_ASSERT(
    FILE_WORK_FRAME(file_chain_write_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_seek_work_t) +
    FILE_WORK_FRAME(file_map_chain_emit_work_t) +
    FILE_WORK_FRAME(file_map_shard_read_work_t) +
    FILE_WORK_FRAME(file_map_load_work_t) +
    FILE_WORK_FRAME(file_map_load_all_work_t) +
    FILE_WORK_FRAME(file_pack_fill_member_work_t) +
    FILE_WORK_FRAME(stfs_meta_pack_absorb_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_ioctl_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_read_work_t) +
    FILE_WORK_FRAME(file_append_fast_work_t) +
    FILE_WORK_FRAME(file_data_relayout_work_t) +
    FILE_WORK_FRAME(file_pack_dissolve_member_work_t) +
    FILE_WORK_FRAME(file_pack_after_evict_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_truncate_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_write_work_t) +
    7u <= STFS_META_WORK_BYTES,
    "work arena must fit every file frame plus alignment padding");
STFS_STATIC_ASSERT((STFS_META_WORK_BYTES & 7u) == 0u, "work arena size alignment");
#undef FILE_WORK_FRAME

