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
#include "map3_internal.h"
#include "chunk_index_internal.h"
#include "lz4_block_internal.h"
#include "chunk_read_internal.h"
#include "chunk_write_internal.h"
#include "chunk_handoff_internal.h"

/*
 * ★task-236a 变异负对照（默认 0；仅测试变异自证用，禁止在交付构建里置 1）：
 *   STFS_FCM_MUT_PAGE_AVAIL       map3 源游标的 avail 按 4 KiB 页边界截断（写块跨页读必红）
 *   STFS_FCM_MUT_SKIP_OLD_RELEASE 改写/截断提交后不释放旧 map3 的 data/table 簇（泄漏判据必红）
 *   STFS_FCM_MUT_EXTENT_CLU_BYTES extent_query 的 byte_length 按 cluster_count×簇大小 报（页语义必红）
 *   STFS_FCM_MUT_SKIP_PACK_EVICT  PACK 成员移交提交后不调 file_pack_after_evict（撤出重建判据必红）
 */
#ifndef STFS_FCM_MUT_PAGE_AVAIL
#define STFS_FCM_MUT_PAGE_AVAIL 0
#endif
#ifndef STFS_FCM_MUT_SKIP_OLD_RELEASE
#define STFS_FCM_MUT_SKIP_OLD_RELEASE 0
#endif
#ifndef STFS_FCM_MUT_EXTENT_CLU_BYTES
#define STFS_FCM_MUT_EXTENT_CLU_BYTES 0
#endif
#ifndef STFS_FCM_MUT_SKIP_PACK_EVICT
#define STFS_FCM_MUT_SKIP_PACK_EVICT 0
#endif


/* ★2026-12-10（Lead）：**只增观测**——写路径三个写点的调用次数（bench io_trace 打印）。
 *   目的：定位“同一簇被写两次”里两个写点分别是谁（判据③a 残留开销审计）。纯计数，不改行为。 */
int stfs_meta_dbg_fill_merge_n = 0;    /* file_block_fill 的 asmb 合并写 */
int stfs_meta_dbg_fill_fallback_n = 0; /* file_block_fill 回退写 */
int stfs_meta_dbg_blockio_n = 0;       /* file_block_io 段写 */
extern int stfs_st_dbg_op;             /* 30 层的“当前 40 层操作”标签（调试） */
unsigned long long stfs_meta_dbg_merge_clu = 0;    /* 合并写最后一次簇号 */
unsigned long long stfs_meta_dbg_fallback_clu = 0; /* 回退写最后一次簇号 */
unsigned long long stfs_meta_dbg_blockio_clu = 0;  /* 段写最后一次簇号 *//*
 * ★2026-12-14（task-86）：**映射块（分片）读取次数**。每读一个映射块 +1；
 *   改前一次映射块读要发 3 次 file_block_io（块头 / NRUN / trailer，同一个簇读三遍），
 *   改后（io_scratch 够大时）只发 1 次 ⇒ 配合 stfs_meta_dbg_blockio_n 可直接算出省下多少次设备读。
 */
unsigned long long stfs_meta_dbg_mapshard_rd = 0ull;
unsigned long long stfs_meta_dbg_mapshard_hit = 0ull;   /* R1：命中 map-shard LRU（不读设备）*/
unsigned long long stfs_meta_dbg_mapdir_build = 0ull;    /* task-17①b：目录缓存建链次数 */
unsigned long long stfs_meta_dbg_mapdir_hit = 0ull;      /* task-17①b：目录缓存命中（直接定位分片） */
unsigned long long stfs_meta_dbg_mapdir_skipped = 0ull;  /* task-17①b：跳过的分片数合计 */
/* H-10：覆写快路 rel_overflow 回退触发次数（旧数据段 >16 条时置位；测试断言标志本身）。 */
unsigned long long g_stfs_dbg_fast_rel_overflow = 0ull;
/* H-09：映射分片发射器的批写/逐片诊断（测试断言 8/4/2 档降级与不连续回退）。
 * batch_max 语义（H-26⑤）：最近一次**成功取得**的批档（8/4/2）；batch_try 本次全失败时不改旧值
 * （保留上一次成功档，不是“当前档”）；调用方判断本次是否成批看 batch_calls 增量。 */
unsigned g_stfs_dbg_emit_batch_max = 0u;
unsigned long long g_stfs_dbg_emit_batch_calls = 0ull;
unsigned long long g_stfs_dbg_emit_batch_clusters = 0ull;
unsigned long long g_stfs_dbg_emit_shard_calls = 0ull;
/* H-09/H-26④：按范围作废 map-shard LRU 的**失效条目累计数**（每作废一条有效条 +1；不是调用次数）。 */
unsigned long long g_stfs_dbg_mapshard_inv = 0ull;
/* ★2026-12-14（task-84）：**批读真的发生过几次**（镜像 ctx->stats.file_batch_reads）。
 *   为什么要有这一格：io_scratch 挂没挂，只有"批读分支真的走了"是功能级证据——
 *   配置值（IoBatchOn/128 KiB）只能证明**驱动给了**，不能证明 40 层**用了**。
 *   >0 ⇒ file.c:5672 那条闸门（io_scratch != NULL && io_scratch_bytes >= 2*payload_bytes）成立且已生效。 */
unsigned long long stfs_meta_dbg_batch_rd_n = 0ull;
/* ★2026-12-14（task-84）：**批读闸门**的两格读数（与上面 BatchRdN 配一对）。
 *   RdGateN    = 用户读路径走到那条闸门的次数（file.c 的 stfs_meta_file_read 里）；
 *   RdGateOkN  = 闸门**成立**（bbuf 真的挂上）的次数。
 *   为什么需要：BatchRdN 只在"真的发生了一次批读"时才涨 —— 小读/无大读的轮次里它恒为 0，
 *   那不能区分"io_scratch 没挂"与"挂了但这次没大读"。RdGateOkN>0 直接证明闸门成立。
 */
unsigned long long g_file_rd_gate_n = 0ull;
unsigned long long g_file_rd_gate_ok_n = 0ull;/*
 * ★ 临时诊断（Lead 2026-11-13 批准；**默认关闭**）：把 `-6`（CORRUPT）钉到具体返回点。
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
 * ★ 覆盖面补丁（Lead 2026-11-13）：`STFS_RET_CORRUPT()` 只替换 `return STFS_ERR_CORRUPT;`，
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

/* ==========================================================================
 * ★ I4（稀疏文件）：**判零的唯一实现**
 * ==========================================================================
 * 语义（Lead 2026-12-15 裁定）：`sparse = 1` 的写里，**整块为零**的数据区不分配簇，
 *   在位置映射里记成**洞段**（`first == STFS_CLUSTER_NONE`，见 meta.h:1001）⇒ 读出为 0。
 *
 * **判零粒度 = 块**（不是字节、不是簇）：块的边界由 `file_block_cap()` 决定
 *   （= payload_bytes − 16 = 4 KiB 簇下的 **4072 B**）。为什么按块：
 *   · 段表（位置映射）的单位就是**簇/块** —— 洞段只能按整块记账（`len` 是簇数），
 *     按字节或按 4096 判零都会造出段表表达不出来的边界；
 *   · 分配单位也是簇 —— "这块要不要一个簇"只有一个答案，判零必须与它同一粒度，
 *     否则会出现"判零说很零、段表却说占簇"的两套账；
 *   · 代价如实：一个只含 1 个非零字节的块仍然整块占簇（4 KiB 簇下最多浪费 4071 B）。
 *     ⚠️ 4 KiB 簇的**可用数据**是 4072 B 而非 4096（8 B 簇头 + 16 B 块头）⇒ 以 4096 为界
 *     观察洞/数据的交接会看到 24 B 的偏移，那是几何，不是缺陷。
 *
 * 何时算"零"（`file_block_is_hole()` 的三条，缺一即数据块）：
 *   ① 写区间覆盖到的字节：必须**真的**全 0（从调用方缓冲看）；
 *   ② 写区间之外的字节：必须是**旧版本已知为零**的区段（旧洞段 / 越过旧尺寸 / 越过成员数据长）；
 *   ③ 其它（含"旧数据块的字节"）⇒ **不判零** —— 为判零去把旧内容读一遍，等于把
 *      一次覆盖写放大成整文件读；宁可少吃一个洞，也不付这笔代价（如实登记在 FREEZE §D-5）。
 *
 * 负对照（变异自证）：`-DSTFS_META_SPARSE_DETECT=0` ⇒ 判零恒假 ⇒ 永远不产生洞
 *   （回到"照常分配满簇"），用例 `test_write_sparse_holes()` 必须红。
 *   这是"判零这一条真的在起作用"的证明形状，不是调试开关。
 */
#ifndef STFS_META_SPARSE_DETECT
#define STFS_META_SPARSE_DETECT 1
#endif

/** 判零模式的三个档位（写路径唯一参数，见 `file_chain_write()`）。 */
#define FILE_HOLE_NONE      0u  /* 不判零：逐字旧行为（sparse=0 且旧版本无洞） */
#define FILE_HOLE_PRESERVE  1u  /* 只保留旧洞（截断 / 非稀疏覆盖一个本就有洞的文件） */
#define FILE_HOLE_CREATE    2u  /* 允许造新洞（sparse != 0） */

/** `n` 字节是否全 0。**唯一**判零实现；`STFS_META_SPARSE_DETECT=0` 时恒 0（负对照）。 */
static uint32_t file_buf_all_zero(const uint8_t *p, uint32_t n)
{
#if STFS_META_SPARSE_DETECT
    uint32_t i;

    if (p == NULL) {
        return 0u;
    }
    for (i = 0u; i < n; i++) {
        if (p[i] != 0u) {
            return 0u;
        }
    }
    return 1u;
#else
    (void)p;
    (void)n;
    return 0u;
#endif
}

/** 该段是否是**洞段**（`first == STFS_CLUSTER_NONE`；见 meta.h:1001 的盘上口径）。 */
static uint32_t file_run_is_hole(stfs_cluster_t first)
{
    return ((uint64_t)first == (uint64_t)STFS_CLUSTER_NONE) ? 1u : 0u;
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
 *   （人类已批："单一推导点 `pack_member_locate`"）。写侧排槽、读侧步进、校验、空隙回收、工具侧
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
 *     内联档（≤ 1992）本来 0 个数据簇，打包只会变差 ⇒ 人类已裁「不打包、保持内联」（§8-Q1，冻结）。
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
        h.map_version != STFS_META_FILE_MAP_VERSION_PACK &&
        h.map_version != STFS_META_FILE_MAP_VERSION_CHUNK) {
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
    } else if (h.map_version == STFS_META_FILE_MAP_VERSION_CHUNK) {
        /* ★task-227 map3：first_blk=0（数据区由 CKI4 头指）、map_blk=CKI4 表首簇、block_count=chunk 数(≥1)。 */
        if (h.first_blk != 0u || h.map_blk == 0u || h.block_count == 0u) {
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
            if (h.map_version == STFS_META_FILE_MAP_VERSION_CHUNK) {
                if (h.block_count == 0u) {
                    STFS_RET_CORRUPT();   /* map3：block_count = chunk 数（≥1） */
                }
            } else if (h.block_count != 1u) {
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
    stfs_st_dbg_op = 4;   /* file_block_io（30 层的 RMW/段写入口） */
    stfs_meta_dbg_blockio_n++;
    stfs_meta_dbg_blockio_clu = (unsigned long long)cluster;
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
/* ★2026-12-14（按需表达 · 读路径合并）：**读路径唯一开关**。
 *   合并前是两个开关：`g_file_batch_read`（机制层：挂不挂批缓冲，默认 1）与
 *   `g_file_reader_batch`（交付层：整段 vs 逐块，默认 0）—— 默认方向相反，是漂移源。
 *   合并前先量了账：交付那处 if/else 的两条路**循环体逐字相同**（`file_reader_read_multi`
 *   就是把内联 while 原样搬进函数，take 的上界本来就被 `avail` 的块边界卡住），
 *   差别只有「谁拥有循环」；真正改设备 I/O 形状的只有**挂不挂批缓冲**。
 *   于是合成一条流：一个循环 + 一个模式值，模式只决定「挂缓冲」那一步走不走。
 *   · 0 = 逐块：不挂批缓冲，每块一次设备请求（旧 `STFS_NO_FILE_BATCH` 形态）。
 *   · 1 = 整段：挂批缓冲，一段一次搬到调用方缓冲（旧 `STFS_READER_BATCH=1` 形态）。
 *   · 2 = **自动（默认）**：缓冲闸门成立 ⇒ 整段，不成立 ⇒ 逐块；闸门与合并前同一条
 *     （`io_scratch != NULL && io_scratch_bytes >= 2 * payload_bytes`）。
 *   两种模式的**返回切分与设备 I/O 序列逐字相同**（同一循环、同一 take 计算），
 *   差别只有设备请求粒度 ⇒ 等价性是构造性的，不是实测凑出来的。 */
int g_file_read_mode = 2;
unsigned long long stfs_meta_dbg_rd_win_hit = 0ull;
unsigned long long stfs_meta_dbg_rd_win_fill = 0ull;
unsigned long long stfs_meta_dbg_rd_cache_hit = 0ull;
unsigned long long stfs_meta_dbg_dbuf_patch = 0ull;      /* R2：等长覆盖成功后的写后 patch 次数 */
unsigned long long stfs_meta_dbg_dbuf_patch_hit = 0ull;  /* R2：patch 窗命中（免数据重读）次数 */
/* H-13 负例取证（仅测试；消费一次自动清零）：1 = 写前把缓存 at.size_bytes 错开 dbuf_patch_size，
 * 2 = 写前把 dbuf_patch_size 置 0。用于验证串联条件里的显式 size 检查真的会拒绝。 */
unsigned g_stfs_dbg_dbuf_forge = 0u;
/* H-13：写失败分支保留 dbuf 的取证计数（失败后 valid 必须为 0；dbuf 字节/长度不丢）。 */
unsigned long long g_stfs_dbg_dbuf_fail_keep = 0ull;
/* H-24：快照冻结口径下 file.c 旧版本释放的份额分解（数据簇/映射簇/其它（attr blob、release_deleted 失败）；
 * 只记实际加进 orphan_clusters 的量）。 */
unsigned long long g_stfs_dbg_orphan_file_data = 0ull;
unsigned long long g_stfs_dbg_orphan_file_map = 0ull;
unsigned long long g_stfs_dbg_orphan_file_other = 0ull;

/* H-27：组内旧簇退休入队（返回 1=已交给 pending 组，调用方不得立即释放）。表满时宁可泄漏
 * （cg_rel_overflow>0，安全方向）也绝不提前释放（提前释放会破坏回滚后的盘上 base 版本）。 */
static int file_cg_defer(stfs_meta_context_t *ctx, uint32_t kind, uint64_t a, uint64_t b,
                         uint64_t c, uint64_t d)
{
    if (ctx == NULL || stfs_meta_cg_pending(ctx) == 0u) { return 0; }
    (void)stfs_meta_cg_rel_push(ctx, kind, a, b, c, d);
    return 1;
}

/* H-27：file.c 内部沿用静态名字，实现统一在 cow.c（dir.c 也用同一入口）。 */
#define file_cg_force_sync_begin stfs_meta_cg_force_sync_begin
#define file_cg_force_sync_end   stfs_meta_cg_force_sync_end

/* H-27 容量预检：实现统一在 cow.c（dir.c 的 create 路径也用同一入口）。 */
static stfs_status_t file_cg_precommit(stfs_meta_context_t *ctx, uint32_t est_tasks,
                                       uint32_t *saved_suspend, uint32_t *forced)
{
    return stfs_meta_cg_precommit(ctx, est_tasks, saved_suspend, forced);
}

static void file_cg_precommit_end(stfs_meta_context_t *ctx, uint32_t saved_suspend, uint32_t forced)
{
    stfs_meta_cg_precommit_end(ctx, saved_suspend, forced);
}
unsigned long long stfs_meta_dbg_pref_128 = 0ull;        /* R2：自适应填窗 128K 次数 */
unsigned long long stfs_meta_dbg_pref_256 = 0ull;        /* R2：自适应填窗 256K 次数 */
unsigned long long stfs_meta_dbg_rs_try = 0ull, stfs_meta_dbg_rs_ok = 0ull, stfs_meta_dbg_rs_pe_fail = 0ull;
unsigned long long stfs_meta_dbg_rs_emit_rc = 0ull, stfs_meta_dbg_rs_fill_skip = 0ull, stfs_meta_dbg_rs_fill_fail = 0ull;
unsigned long long stfs_meta_dbg_rs_fill_rc = 0ull, stfs_meta_dbg_rs_ob = 0ull, stfs_meta_dbg_rs_nb = 0ull, stfs_meta_dbg_rs_old_mod = 0ull;
unsigned long long stfs_meta_dbg_rs_fill_rd_rc = 0ull, stfs_meta_dbg_rs_fill_hdr_rc = 0ull, stfs_meta_dbg_rs_fill_wr_rc = 0ull;

void stfs_meta_read_mode_set(int mode)
{
    g_file_read_mode = (mode >= 0 && mode <= 2) ? mode : 2;
}

/* 2026-12-03（尽力原则）：写侧按用途归因——映射块 / 提交（日志+总账）/ 其余。 */
unsigned long long g_stfs_dbg_wb_map = 0ull;
unsigned long long g_stfs_dbg_wb_commit = 0ull;
static unsigned long long g_stfs_dbg_wb_snap = 0ull;
static unsigned long long g_stfs_dbg_wb_of(const stfs_meta_context_t *c)
{ return (c != NULL) ? c->storage.io_write_bytes : 0ull; }
/* 2026-12-03(判据③a)：读路径是否用映射直接定位(免逐块从块 0 走链)。**当前默认 1 = 新行为**；
 *   0 = 逐字旧行为（从块 0 逐块前进到目标位置）。使用点在 file.c:5743。 */
int g_file_reader_seek = 1;

void stfs_meta_reader_seek_set(int on)
{
    g_file_reader_seek = (on != 0) ? 1 : 0;
}
/* ★2026-12-15（判据③a · task-67 A）：追加快路把旧末块的「改 used + 填新字节」合成**一次**整簇写。
 *   0 = 关（逐字旧行为：先 fill 一次范围写、再 used 一次范围写 = 2 次读-改-写）；
 *   1 = 开（**默认**；在 ctx->io_scratch 够大且独占时，组装 [新块头][旧 used 段][新字节] 走一次
 *       stfs_st_cluster_write_headed = 1 次读-改-写；闸门不成立时仍走旧两写）。
 *   为什么需要缓冲：旧内容 [16,16+lused) 与块头 used 不邻接，合成一次写必须先读旧段；
 *   复用调用方的 io_scratch（不动态分配，守 INV-2）。
 *   R-21（2026-12-31 定）：默认开启；合规追加路径每笔少 1 读 + 1 写（task-67 A 的 O1–O4 已有牙）。 */
int g_stfs_append_tail_merge = 1;

void stfs_meta_append_tail_merge_set(int on)
{
    g_stfs_append_tail_merge = (on != 0) ? 1 : 0;
}
/* 观测：合并写实际执行次数（证明开关打开时真的走了新路；关掉恒 0）。 */
unsigned long long g_stfs_dbg_tail_merge_ops = 0ull;
/* 2026-12-03(判据③d/C3)：读前是否逐块验证整段。**当前默认 0 = 跳过**（新行为）：
 *   0 ⇒ 只保留分配/结构检查（`pre_ok` 循环，fail-closed），跳过"把块内容再读上来验块头"那一遍
 *        ——它与交付路径的 CRC32C 重复（使用点 file.c:5220）；
 *   1 ⇒ 旧行为（逐块读上来验块头）。
 *   ⚠️ 本注释此前写反过（"1=旧行为(默认)"），审计把它算作"注释骗人"（E4）；
 *     改默认值会改行为，须单独一轮判据③d 回归，别顺手改。 */
int g_file_read_validate_blocks = 0;

void stfs_meta_read_validate_blocks_set(int on)
{
    g_file_read_validate_blocks = (on != 0) ? 1 : 0;
}
/* ★2026-12-03（判据②，C3）：读路径推导块内 used（非末块必满），省掉每块一次块头读。 */
static int g_file_derive_used = 1;

void stfs_meta_file_derive_used_set(int on)
{
    g_file_derive_used = (on != 0) ? 1 : 0;
}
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

/* ==========================================================================
 * ★映射链流式原语（2026-12-21，拆 FILE_CHAIN_MAX_SEGS 内存墙）：
 *   盘上段表本来就是**分片链**（每片 ≤128 段，见《段表链化-设计说明》），段数在设计上无上限。
 *   以前 256 只是本文件内若干定长数组（读者整图缓存在栈/工作区）带来的**内存墙**：
 *   段数一过 256 就 BUFFER_TOO_SMALL，写路径被迫整链重排。这里把「读链」做成**有界内存游标**：
 *   内存只留当前一个分片（file_map_shard_t），沿链前进时逐片换入；段数上限只剩盘空间/调用方内存。
 *   链遍历仍只走唯一实现 file_map_iter_next（判据 A–F 一条不松）。
 * ========================================================================== */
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

/** 段表链**遍历游标**：`runs_bound` = 遍历上界（判据 F）。 */
typedef struct file_map_iter {
    stfs_meta_context_t *ctx;
    stfs_cluster_t next_blk;
    uint32_t shards_seen;
    uint64_t runs_seen;
    uint64_t len_seen;
    uint64_t runs_bound;
} file_map_iter_t;

/** 有界内存的段表游标：一次只驻留一个分片，逐段吐出（段数无上限）。 */
typedef struct file_map_stream {
    file_map_iter_t it;
    file_map_shard_t sh;
    uint32_t idx;
    uint32_t active;
} file_map_stream_t;

typedef struct file_map_verify_work {
    file_map_stream_t st;
} file_map_verify_work_t;

static void file_map_iter_init(file_map_iter_t *it, stfs_meta_context_t *ctx,
                               stfs_cluster_t map_blk, uint64_t runs_bound);
static stfs_status_t file_map_iter_next(file_map_iter_t *it, file_map_shard_t *out, uint32_t *has);
static stfs_status_t file_map_shard_read(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                         file_map_shard_t *sh);
static void file_map_stream_init(file_map_stream_t *st, stfs_meta_context_t *ctx,
                                 stfs_cluster_t map_blk, uint64_t block_count);
static void file_map_stream_init_seek(file_map_stream_t *st, stfs_meta_context_t *ctx,
                                      stfs_cluster_t map_blk, uint64_t block_count,
                                      uint64_t target_block, uint64_t *out_block_before);
static stfs_status_t file_map_stream_next(file_map_stream_t *st, stfs_cluster_t *first,
                                          uint32_t *len, uint32_t *has);
static stfs_status_t file_map_runs_verify(stfs_meta_context_t *ctx,
                                          const stfs_meta_file_head_t *fh,
                                          uint32_t *out_runs, uint32_t *out_has_hole);
static stfs_status_t file_map_validate_stream(stfs_meta_context_t *ctx,
                                              const stfs_meta_file_head_t *fh,
                                              uint32_t check_alloc, uint64_t b0, uint64_t b1,
                                              uint32_t check_sum, uint64_t size);
static stfs_status_t file_map_runs_verify_impl(stfs_meta_context_t *ctx,
                                               const stfs_meta_file_head_t *fh,
                                               file_map_stream_t *st,
                                               uint32_t *out_runs, uint32_t *out_has_hole,
                                               stfs_cluster_t *out_last_first,
                                               uint32_t *out_last_len);
static stfs_status_t file_map_validate_stream_impl(stfs_meta_context_t *ctx,
                                                   const stfs_meta_file_head_t *fh,
                                                   file_map_stream_t *st,
                                                   uint32_t check_alloc, uint64_t b0, uint64_t b1,
                                                   uint32_t check_sum, uint64_t size);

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
 * 2026-12-24（b228 L2a）：32→64 簇 = 256 KiB/批。块头数组三处（file_chain_write_work_t/
 * file_append_fast_work_t/file_overwrite_fast_work）已在 2026-12-21 随工作结构进 work arena，
 * 不再占内核栈；栈约束仍由 check_hot_stack_frames（及 -Wframe-larger-than=2048）守，
 * 不由本常量守。夹取点（3201/3299/9635/10227）自动跟随；分配退化到 32 簇 extent 时仍夹回 32。
 * 收益：IoWriteOps 24.2→约 20.2（1MiB）、81.3→约 49.3（8MiB）；真实 IRP 数要等 chunk 128 才降。
 */
#define FILE_IO_BATCH_MAX 64u   /* b238/#35：重估 L2a——b227 基线自身也有 100ms 超时，回 64 簇（与 256 KiB staging 对齐）做 A/B */
/*
 * ★判据③（写放大双轨）· COW 拷贝侧的**读合并**开关。默认 **1 = 合并**。
 *
 * 管的是 `file_block_fill` 里"块内这一段来自旧内容"那条支路：合并时把整块旧内容
 * **一次**读进组装缓冲的最终位置（每块 1 笔设备读）；关掉（0）就逐字回到改前的
 * 512 B 分段读（每块 8 笔）。
 *
 * 为什么默认开：它只改"从哪里读旧字节"，不改写点、写序、写内容（写仍是同一笔
 * [块头][整块数据]）⇒ 崩溃一致性零影响，而覆盖写路径的读放大 8.1× → 1.05×。
 * 为什么要有开关：这是"不改变语义"的证明形状 —— 用 `-DSTFS_META_FILL_READ_MERGE=0`
 * 编一份，`io-count` 必须与改前**逐字相同**（回退证明见 docs/）。
 */
#ifndef STFS_META_FILL_READ_MERGE
#define STFS_META_FILL_READ_MERGE 1
#endif
/*
 * ★A 档（2026-12-14，判据③ 写放大双轨）· COW 拷贝侧的**写合并**开关。默认 **1 = 合并**。
 *
 * 管的是 `file_chain_write_impl` 块循环里「块的数据区与本次写区间**不相交**」（纯旧内容）那批块：
 *   合并时把**连续 n 个满块**的旧内容读进一块大缓冲的 `datas` 段，组 heads，再**一笔**设备写
 *   （`stfs_st_write_clusters_headed`；n 由 io_scratch 尺寸动态定，128 KiB ⇒ 16 簇）；
 *   关掉（0）就逐字回到改前的「每块一笔 `[块头][整块数据]` 写」（`file_block_fill`）。
 *
 * 为什么默认开：**写点、写序、写内容三者都不变** —— 同一批新簇、同段内块号升序、每簇字节仍是
 *   `[16 B 块头][cap 数据]` + 同一个 `stfs_st_cluster_seal` ⇒ 崩溃一致性零影响；而「4 KiB 覆盖进
 *   8 MiB」的设备写 2,069 → 147。
 * 为什么要有开关：这是「不改变语义」的证明形状 —— 用 `-DSTFS_META_WRITE_MERGE=0` 编一份，
 *   `io-count` 必须与改前**逐字相同**（回退证明见 docs/）。
 */
#ifndef STFS_META_WRITE_MERGE
#define STFS_META_WRITE_MERGE 1
#endif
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
unsigned long long stfs_debug_map_blk = 0ull;
unsigned int stfs_debug_map_n = 0u;
unsigned int stfs_debug_map_first_lo = 0u;
unsigned int stfs_debug_map_len0 = 0u;
unsigned long long stfs_debug_chain_first = 0ull;
unsigned int stfs_debug_chain_ndata = 0u;
unsigned int stfs_debug_chain_nseg = 0u;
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

/*
 * ★task-236a：map3（压缩映射）源信息 —— 提前到读游标之前声明，供 file_reader_init_chunk()/
 *   file_reader_chunk_read() 与 extent_query 的 map3 分支共用（定义/校验仍在 file_cm_* 段，唯一实现）。
 *   file_cm_validate / file_cm_page_decode / file_cm_extent_query 在本文件后段定义，这里只放原型。
 */
typedef struct file_cm_info {
    uint32_t chunk_pages;
    uint32_t chunk_count;
    uint32_t page_count;
    uint32_t data_clusters;
    uint32_t table_bytes;
    uint32_t table_clusters;
    uint64_t data_first;
    uint64_t file_size;
} file_cm_info_t;

static stfs_status_t file_cm_validate(stfs_meta_context_t *ctx, stfs_cluster_t table_first,
                                      uint32_t block_count, uint64_t file_size,
                                      file_cm_info_t *info);
static stfs_status_t file_cm_page_decode(stfs_meta_context_t *ctx, stfs_cluster_t table_first,
                                         const file_cm_info_t *info, uint32_t page,
                                         uint8_t *sbuf, uint8_t *pagebuf);
static stfs_status_t file_cm_extent_query(stfs_meta_context_t *ctx, const stfs_meta_file_head_t *fh,
                                          uint64_t size, uint64_t cs,
                                          const stfs_extent_query_options_t *opts,
                                          stfs_extent_query_result_t *out);
/* ★task-245：pack 收纳对 map3 源的 hdr 读取与旧段释放（定义在 file_cm_* 段） */
static stfs_status_t file_cm_hdr_load(stfs_meta_context_t *ctx, stfs_cluster_t table_first,
                                      uint32_t block_count, uint64_t file_size,
                                      file_cm_info_t *out);
static void file_cm_release_old(stfs_meta_context_t *ctx, stfs_cluster_t table_first,
                                const file_cm_info_t *info);

/** 顺序读游标：一次初始化后按文件偏移顺序读取旧内容（写路径要"保留未覆盖的旧字节"）。 */
typedef struct file_reader {
    stfs_meta_context_t *ctx;
    uint32_t mode;            /* 0 = 载荷内布局；1 = 独立簇块链（v1 走 next）；2 = 位置映射（v2 权威）；
                               * 3 = **pack 成员**（B2 步骤 4：数据住在共享 pack 的一个槽里）；
                               * 4 = **map3 源**（task-236a：旧内容是 CKI4 压缩映射描述的字节流，
                               *     按文件偏移跨页读；init 已在 file_cm_validate 整表校验过） */
    const uint8_t *payload;
    uint32_t payload_len;
    uint32_t cap;
    stfs_cluster_t cur_blk;
    uint32_t cur_index;
    uint64_t cur_off;
    uint32_t cur_used;
    /*
     * ★ I4（稀疏）：当前块是不是**洞**（`map_first[run] == STFS_CLUSTER_NONE`）。
     *   `cur_hole != 0` ⇒ 本块**没有簇**：`cur_blk` 保持 0、读一律补 0、绝不落盘/读盘。
     *   为什么放游标里而不是让每个调用点自己查映射：**洞的知情人只有映射**，
     *   而"当前块属于哪一段"的权威判定在这里（`map_run`）——第二份推导就是第二套实现。
     */
    uint32_t cur_hole;
    uint32_t cur_next;        /* **仅 v1**（走链）用；v2 块头没有 next 字段（T12 物理删除 ✓） */
    uint32_t chain_count;
    /*
     * v2：位置映射 = 权威的块序（段表按物理邻接合并；段内块号 = 首簇 + 下标）。
     * ★2026-12-21（拆 256 段内存墙）：不再把整张段表塞进定长数组 —— 只留**流式游标**
     *   （当前一个分片，file_map_stream_t），沿链逐片换入；段数无上限。
     */
    stfs_cluster_t map_blk;
    uint64_t map_block_count;
    file_map_stream_t map_st;
    uint32_t map_left;        /* 当前段内**含当前块**还剩几块 */
    /* 旧内容判零扫描（file_reader_range_known_zero）专用游标
     *   （与主读游标分开：判零在写规划阶段按块序扫描，主游标同时在读旧字节） */
    file_map_stream_t hole_st;
    uint32_t hole_valid;
    uint64_t hole_blk0;       /* 当前判零段的块序起点 */
    stfs_cluster_t hole_first;
    uint32_t hole_len;
    /*
     * ★2026-12-03（判据②：请求合并，C2 有界）：**数据块批量读缓冲**。
     *   只在用户读路径（stfs_meta_file_read）里挂上，指向调用方给的 ctx->io_scratch
     *   （尺寸由调用方定，通常是 128 KiB ⇒ 一次 32 块 = 128 KiB 的请求）；
     *   其它调用点（写路径的回读等）保持 bbuf == NULL ⇒ 逐块读，行为不变。
     *   bcnt == 0 表示缓冲里没有可用块。
     */
    uint8_t *bbuf;
    uint32_t bbytes;
    uint32_t bidx;            /* 缓冲覆盖的起始块序号 */
    uint32_t bcnt;            /* 缓冲里有多少块（0 = 无效） */
    /*
     * ★2026-12-14（过读修复）：**本次读调用还剩多少字节**。
     *   只由用户读路径的交付循环（stfs_meta_file_read）在每次 file_reader_read 前写入；
     *   其它调用点（写路径的回读等）保持 0 = 未声明 ⇒ 批窗口不夹，行为逐字不变。
     *   为什么需要：`bbuf` 是**单次** stfs_meta_file_read 的工作区（该函数在出口
     *   `work_used = mark` 即回收），而批窗口原来只夹「段内剩余 / 链剩余」⇒ 读 4 KiB 也预读 64 簇
     *   （256 KiB），预读出来的 63/64 再没有第二次调用会用到（实测过读 64×）。
     */
    uint64_t req_left;        /* 0 = 未声明（写路径回读等）⇒ 不夹 */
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
    /* ★task-236a：map3 源（mode == 4）—— cm 由 file_reader_init_chunk() 填（整表校验后）；
     *   cm_on=1 表示 cm 可用，改写/截断提交后的旧簇释放也读这份（不重读盘、无提交后失败窗口）。 */
    file_cm_info_t cm;
    stfs_cluster_t cm_table;
    uint32_t cm_on;
} file_reader_t;

/* 2026-12-03(判据③a)：用映射段表**直接定位**到第 index 块，免去"从块 0 逐块前进"。
 *   为什么正确：v2 的块序权威就是映射段表(mfirst/mlen)，非末块 used == cap（映射校验保证），
 *   末块的 used 仍需读一次块头（1 次读，不再走整条链）。
 *   为什么安全：只设置游标初值；后续 avail/read 的断言与 CRC 校验一字未改。 */
static stfs_status_t file_reader_seek(file_reader_t *rd, uint32_t index)
{
    uint64_t acc = 0u;

    if (rd == NULL) { return STFS_ERR_INVALID_ARG; }
    if (rd->mode != 2u || index == 0u) { return STFS_OK; }   /* 非映射模式/0 ⇒ 保持原语义 */
    /* task-17①b：目录缓存命中 ⇒ 直接跳到含 index 的分片（acc = 该片之前累计块数）；
     * 无目录（>64 片/结构异常/首次 build 失败）⇒ 从链首走原路。 */
    file_map_stream_init_seek(&rd->map_st, rd->ctx, rd->map_blk, rd->map_block_count,
                              (uint64_t)index, &acc);
    for (;;) {
        stfs_cluster_t rf = 0u;
        uint32_t rl = 0u;
        uint32_t has = 0u;
        stfs_status_t rc = file_map_stream_next(&rd->map_st, &rf, &rl, &has);

        if (rc != STFS_OK) { return rc; }
        if (has == 0u) { break; }
        if ((uint64_t)index < acc + (uint64_t)rl) {
            uint32_t within = (uint32_t)((uint64_t)index - acc);
            /*
             * ★ I4：洞段**没有簇号**可加 —— 落点保持 0，并由 `cur_hole` 挡住所有设备读/
             *   写（`first + within` 对洞段会算出天文数字的伪簇号）。
             *   洞段的块**一律满 cap**：只有整个文件的**末块**才可能不满，而末块的 0 由
             *   调用方按 `size`/`old_size` 夹住（读路径 take ≤ readable，写路径 got_old ≤
             *   old_size − foff）⇒ 这里报 cap 只会"多报可用"，不会多读一个字节。
             */
            rd->cur_hole = file_run_is_hole(rf);
            rd->cur_blk = (rd->cur_hole != 0u) ? 0u : (rf + within);
            rd->map_left = rl - within;
            rd->cur_index = index;
            rd->cur_off = (uint64_t)index * (uint64_t)rd->cap;
            rd->bcnt = 0u;
            rd->bidx = 0u;
            if (rd->cur_hole != 0u) {
                rd->cur_used = rd->cap;
            } else if (index + 1u >= rd->chain_count) {
                rc = file_block_read_hdr(rd->ctx, rd->cur_blk, FILE_BH_V2, NULL, &rd->cur_used, NULL);
                if (rc != STFS_OK) { return rc; }
            } else {
                rd->cur_used = rd->cap;
            }
            return STFS_OK;
        }
        acc += (uint64_t)rl;
    }
    STFS_RET_CORRUPT();      /* index 超出映射总块数 ⇒ 与头/尺寸自相矛盾 */
}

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
            /* ★ I4：洞段内没有"下一簇"可加（cur_blk 保持 0 = 无簇） */
            if (rd->cur_hole == 0u) {
                rd->cur_blk += 1u;                /* 同一段内 ⇒ 物理紧邻 ✓ */
            }
        } else {
            stfs_cluster_t rf = 0u;
            uint32_t rl = 0u;
            uint32_t has = 0u;
            stfs_status_t nrc = file_map_stream_next(&rd->map_st, &rf, &rl, &has);

            if (nrc != STFS_OK) { return nrc; }
            if (has == 0u) {
                STFS_RET_CORRUPT();          /* 映射段已用完却还要前进 */
            }
            rd->cur_hole = file_run_is_hole(rf);
            rd->cur_blk = (rd->cur_hole != 0u) ? 0u : rf;
            rd->map_left = rl;
        }
        rd->cur_index += 1u;
        rd->cur_off += (uint64_t)rd->cur_used;
        if (rd->cur_index >= rd->chain_count) {
            STFS_RET_CORRUPT();              /* 越过声明的块数 */
        }
        if (rd->cur_hole != 0u) {
            /* ★ I4：洞块没有块头可读 ⇒ 容量按满块报（末块由调用方按 size 夹住，见 seek 处的说明） */
            rd->cur_used = rd->cap;
        } else if (g_file_derive_used != 0 && (rd->cur_index + 1u) < rd->chain_count) {
            /* 非末块：映射校验已保证 used == cap（Σused == size 且非末块满）⇒ 不读头。
             * 块头字节受整簇 CRC32C 保护，改坏它会在读载荷时被抓住。 */
            rd->cur_used = rd->cap;
            stfs_meta_ctx_i(rd->ctx)->stats.block_hdr_skipped += 1u;
        } else {
            rc = file_block_read_hdr(rd->ctx, rd->cur_blk, FILE_BH_V2, NULL, &rd->cur_used, NULL);
            if (rc != STFS_OK) {
                return rc;
            }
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
static stfs_status_t file_reader_init_ex(stfs_meta_context_t *ctx, const uint8_t *payload,
                                        uint32_t payload_len, const stfs_meta_file_head_t *fh,
                                        file_reader_t *rd, uint32_t verify_chain)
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
         * ★2026-12-21（拆 256 段内存墙）：不再把整张段表装进定长数组。先沿**整条链**流式过一遍
         *   结构判据（A–F + 首段/总长/邻接/洞标志同口，见 file_map_runs_verify），再用流式游标
         *   从首片读起；内存只留当前一个分片 ⇒ 段数上限跟随盘空间，不再有 256 的墙。
         */
        stfs_status_t rc = STFS_OK;
        stfs_cluster_t rf = 0u;
        uint32_t rl = 0u;
        uint32_t has = 0u;

        if (verify_chain != 0u) {
            rc = file_map_runs_verify(ctx, fh, NULL, NULL);
            if (rc != STFS_OK) { return rc; }
        }
        rd->mode = 2u;
        rd->map_blk = fh->map_blk;
        rd->map_block_count = fh->block_count;
        file_map_stream_init(&rd->map_st, ctx, fh->map_blk, fh->block_count);
        rc = file_map_stream_next(&rd->map_st, &rf, &rl, &has);
        if (rc != STFS_OK) {
            return rc;
        }
        if (has == 0u || rf != fh->first_blk) {
            STFS_RET_CORRUPT();              /* 映射与头不自洽 ⇒ 拒（不猜） */
        }
        /*
         * ★ I4（稀疏）：首段可以是**洞段**（文件以洞开头，甚至整个文件都是洞）。
         *   此时头里的 `first_blk` 就是 `STFS_CLUSTER_NONE`（= 段表首段的 first，口径与
         *   meta.h:1001 同一处：**头与段表首段必须同值**）⇒ 上面的交叉校验照旧成立，
         *   而"洞段没有簇号"这件事只由 `cur_hole` 表达（cur_blk 保持 0）。
         */
        rd->cur_hole = file_run_is_hole(rf);
        rd->cur_blk = (rd->cur_hole != 0u) ? 0u : rf;
        rd->cur_index = 0u;
        rd->cur_off = 0u;
        rd->map_left = rl;
        if (rd->cur_hole != 0u) {
            rd->cur_used = rd->cap;          /* 洞块无块头可读（末块仍由调用方按 size 夹住） */
        } else if (g_file_derive_used != 0 && (rd->cur_index + 1u) < rd->chain_count) {
            rd->cur_used = rd->cap;          /* 首块也是非末块 ⇒ 必满，不读头 */
            stfs_meta_ctx_i(ctx)->stats.block_hdr_skipped += 1u;
        } else {
            rc = file_block_read_hdr(ctx, rd->cur_blk, FILE_BH_V2, NULL, &rd->cur_used, NULL);
            if (rc != STFS_OK) {
                return rc;
            }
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

/* 默认入口：先整链结构校验（判据 A–F + 首段/邻接/洞标志），供只读/普通写路径。 */
static stfs_status_t file_reader_init(stfs_meta_context_t *ctx, const uint8_t *payload,
                                     uint32_t payload_len, const stfs_meta_file_head_t *fh,
                                     file_reader_t *rd)
{
    return file_reader_init_ex(ctx, payload, payload_len, fh, rd, 1u);
}

/* task-17①c-2：调用方已把整链校验并入 emit 单趟（旧链在工作区里仍是权威且旧头未提交）⇒
 * 读游标只做首片装载/首段同头交叉校验，不再为建游标先扫一遍整链。 */
static stfs_status_t file_reader_init_noverify(stfs_meta_context_t *ctx, const uint8_t *payload,
                                               uint32_t payload_len,
                                               const stfs_meta_file_head_t *fh, file_reader_t *rd)
{
    return file_reader_init_ex(ctx, payload, payload_len, fh, rd, 0u);
}

/**
 * ★task-236a：**map3 源**的读游标（`mode == 4`）。
 *
 * 与 mode 2/3 的不同：map3 文件的数据由 CKI4 压缩映射描述（map_blk = 表首簇、block_count = chunk 数、
 *   first_blk == 0），**没有**块链可走、也没有 pack 行表；旧内容的权威长度 = 属性记录给的 `file_size`。
 *   语义是**连续字节流**：`file_reader_avail` 报 `file_size - off`（只到 EOF，不按 4 KiB 页/块边界切 ——
 *   写侧 `file_chain_write` 按**新块 cap**（4088 B）读旧内容，会跨 4 KiB 页边界；按页截断就短读成 CORRUPT）。
 *   `file_reader_read` 逐页解码（`file_cm_page_decode`，整表 CRC/描述符链在 init 时已由
 *   `file_cm_validate` 整表校验过）后拷出任意 [off, off+len) 片断。
 *
 * 判据（缺一条即拒，不猜）：头形制 `map_version == CHUNK`、`first_blk == 0`、`map_blk != 0`、
 *   `block_count >= 1`；整表 `file_cm_validate`（魔数/版本/K/描述符链/CIX4/blob/整表 CRC/区间）。
 */
static stfs_status_t file_reader_init_chunk(stfs_meta_context_t *ctx,
                                            const stfs_meta_file_head_t *fh,
                                            uint64_t file_size, file_reader_t *rd)
{
    stfs_status_t rc;

    if (ctx == NULL || fh == NULL || rd == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (fh->map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK || fh->first_blk != 0u ||
        fh->map_blk == 0u || fh->block_count == 0u) {
        STFS_RET_CORRUPT();   /* 自称 map3 却缺件/自相矛盾 ⇒ 拒（不猜成别的形制） */
    }
    (void)memset(rd, 0, sizeof(*rd));
    rd->ctx = ctx;
    rd->cap = file_block_cap(ctx);
    rd->mode = 4u;
    rd->cm_table = fh->map_blk;
    rc = file_cm_validate(ctx, fh->map_blk, fh->block_count, file_size, &rd->cm);
    if (rc != STFS_OK) {
        return rc;             /* 整表任何一处坏 ⇒ 原样红（不"尽量读"） */
    }
    rd->cm_on = 1u;
    return STFS_OK;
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
                                          uint64_t file_size,
                                          file_reader_t *rd)
{
    if (fh == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (fh->map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK) {
        return file_reader_init_pack(ctx, fh, file_id, rd);
    }
    if (fh->map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
        return file_reader_init_chunk(ctx, fh, file_size, rd);   /* ★task-236a：map3 源 */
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
    if (rd->mode == 4u) {
        /*
         * ★task-236a：map3 源是**连续字节流**（压缩页对写侧不可见）⇒ avail 只到 EOF。
         *   不按 4 KiB 页边界切：file_chain_write 按**新块 cap**（4088 B）读旧内容，跨页是常态。
         */
        if (rd->cm_on == 0u || off >= rd->cm.file_size) {
            STFS_RET_CORRUPT();   /* 越过旧内容末界 ⇒ 旧头/尺寸自相矛盾，如实拒 */
        }
        *out_avail = rd->cm.file_size - off;
#if STFS_FCM_MUT_PAGE_AVAIL
        {
            uint64_t to_page = (uint64_t)STFS_CI_PAGE_BYTES -
                               (off % (uint64_t)STFS_CI_PAGE_BYTES);
            if (*out_avail > to_page) { *out_avail = to_page; }
        }
#endif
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

#ifdef STFS_DBG_IO_BANDS
extern unsigned long long g_stfs_dbg_fx_rcl;
#define STFS_DBG_CNTFX(n) (g_stfs_dbg_fx_rcl += (unsigned long long)(n))
#else
#define STFS_DBG_CNTFX(n) (0ull)
#endif

#ifdef STFS_DBG_IO_BANDS
extern unsigned long long g_stfs_dbg_rr_calls, g_stfs_dbg_rr_bytes;
extern unsigned long long g_stfs_dbg_win[64][4];
extern unsigned long long g_stfs_dbg_rr_win, g_stfs_dbg_rr_fb;
extern unsigned int g_stfs_dbg_win_n;
#endif
/**
 * ★task-236a：map3 源的**字节范围读**（任意 [off, off+len)，可跨 4 KiB 页）——
 *   逐页走 `file_cm_page_decode`（表已在 init 整表校验过；这里不再重读整表），拷出片断。
 *   工作区：一次申请 2×4 KiB（sbuf/pagebuf），出口复位到进入时的 mark（异常安全）。
 */
static stfs_status_t file_reader_chunk_read(file_reader_t *rd, uint64_t off, uint32_t len,
                                             uint8_t *dst)
{
    stfs_meta_context_t *ctx = rd->ctx;
    uint32_t mark = stfs_meta_ctx_i(ctx)->work_used;
    uint8_t *tmp;
    uint8_t *sbuf;
    uint8_t *pagebuf;
    uint64_t done = 0u;
    stfs_status_t rc = STFS_OK;

    tmp = (uint8_t *)stfs_meta_work_acquire(ctx, (uint32_t)(2u * (uint32_t)STFS_CI_PAGE_BYTES));
    if (tmp == NULL) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    sbuf = tmp;
    pagebuf = tmp + STFS_CI_PAGE_BYTES;
    while (done < (uint64_t)len) {
        uint64_t foff = off + done;
        uint32_t page = (uint32_t)(foff / (uint64_t)STFS_CI_PAGE_BYTES);
        uint32_t poff = (uint32_t)(foff % (uint64_t)STFS_CI_PAGE_BYTES);
        uint64_t lpage;
        uint32_t take;

        if (page >= rd->cm.page_count) { rc = STFS_CORRUPT_CODE(); break; }
        lpage = (page + 1u < rd->cm.page_count)
                    ? (uint64_t)STFS_CI_PAGE_BYTES
                    : (rd->cm.file_size - (uint64_t)page * (uint64_t)STFS_CI_PAGE_BYTES);
        if ((uint64_t)poff >= lpage) { rc = STFS_CORRUPT_CODE(); break; }
        take = (uint32_t)(lpage - (uint64_t)poff);
        if ((uint64_t)take > (uint64_t)len - done) { take = (uint32_t)((uint64_t)len - done); }
        rc = file_cm_page_decode(ctx, rd->cm_table, &rd->cm, page, sbuf, pagebuf);
        if (rc != STFS_OK) { break; }
        (void)memcpy(dst + (size_t)done, pagebuf + (size_t)poff, (size_t)take);
        done += (uint64_t)take;
    }
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return rc;
}
static stfs_status_t file_reader_read(file_reader_t *rd, uint64_t off, uint32_t len,
                                     uint8_t *dst)
{
#ifdef STFS_DBG_IO_BANDS
    g_stfs_dbg_rr_calls++; g_stfs_dbg_rr_bytes += (unsigned long long)len;
#endif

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
    if (rd->mode == 4u) {
        return file_reader_chunk_read(rd, off, len, dst);   /* ★task-236a：map3 源 */
    }
    /*
     * ★ I4（稀疏）：**洞块读 0** —— 不是"读旧簇"、也不是报错。
     *   放在 bbuf 批读之前：洞块没有簇，谈"预读"没有意义；也绝不能进
     *   `file_block_io(cur_blk = 0)`（0 = 无对象哨兵，会把别的对象读进来）。
     *   `len ≤ avail` 已在上面由 `file_reader_avail` 判过（与数据块同一口径）。
     */
    if (rd->cur_hole != 0u) {
        (void)memset(dst, 0, (size_t)len);
        return STFS_OK;
    }
    /* ★2026-12-03（判据②）：**一次读一整批连续块**（≥64 KiB 的请求），而不是每块一次。
     *   只在挂了 bbuf（用户读路径）且 mode == 2 时生效；缓冲不够两块就退回逐块读。
     *   批读的边界**不跨映射段**（段内物理连续，段间不保证），且不越过链长。 */
    if (rd->bbuf != NULL && rd->ctx->payload_bytes != 0u) {
        const uint32_t pv = rd->ctx->payload_bytes;
        const uint32_t off_in_blk = (uint32_t)(off - rd->cur_off);

        if (!(rd->bcnt != 0u && rd->cur_index >= rd->bidx &&
              rd->cur_index < (rd->bidx + rd->bcnt))) {
            uint32_t take = rd->bbytes / pv;
            uint32_t left_run = rd->map_left;
            uint32_t left_chain = (rd->cur_index < rd->chain_count)
                                      ? (rd->chain_count - rd->cur_index) : 0u;
            uint32_t left_req = 0u;   /* 0 = 调用方未声明本次剩余 ⇒ 不夹（写路径回读等） */

            /*
             * ★2026-12-14（过读修复）：**还要夹「本次读调用还剩多少字节」**。
             *   改前只夹段内剩余与链剩余 ⇒ 本次读 4 KiB 也预读 bbytes/pv = 64 簇
             *   （256 KiB），过读 64×；而 `bbuf` 是单次 stfs_meta_file_read 的工作区，
             *   预读出来的块**不会有第二次调用**来消费。
             *   下限 max(need, 16)：16 簇 = 64 KiB，保住判据② 的合并粒度（单次仍 ≥64 KiB）。
             *   need = ceil(req_left / 每块**数据**字节)：每块在 bbuf 里的步长是 pv，其中
             *   STFS_META_FILE_BLOCKHEAD_BYTES 是块头 ⇒ 数据只有 pv - 16；按 pv 去除会
             *   少算块数（尾块掉进下一次批读，白丢一次合并）。
             */
            if (rd->req_left != 0u) {
                const uint32_t pdata = pv - (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES;
                uint64_t nb = (pdata == 0u) ? 0u
                                            : ((rd->req_left + (uint64_t)pdata - 1u) /
                                               (uint64_t)pdata);
                if (nb < 16u) { nb = 16u; }
                left_req = (nb > (uint64_t)0xffffffffu) ? 0xffffffffu : (uint32_t)nb;
            }

            if (take > left_run) { take = left_run; }
            if (take > left_chain) { take = left_chain; }
            if (left_req != 0u && take > left_req) { take = left_req; }
            if (take >= 2u) {
                /* ★必须用 stfs_st_read_clusters（真正的批量入口）：stfs_st_read 虽然接受
                 *   连续范围，但内部仍**逐簇**下发请求——实测 66 次批量调用换来的设备读次数
                 *   与逐块读完全相同（4,377），说明它没合并。
                 *   read_clusters 一次读 n 簇，且**返回的就是去掉簇头后的 payload 序列**
                 *   （每块 pv 字节，块头就在 payload 开头），正是本层要的布局。 */
                stfs_st_io_result_t bio;
                stfs_status_t brc;

                memset(&bio, 0, sizeof(bio));
                bio.struct_size = (uint32_t)sizeof(bio);
                brc = stfs_st_read_clusters(rd->ctx->storage_handle, rd->cur_blk, take, rd->bbuf,
                                            rd->bbytes, (uint32_t)STFS_VERIFY_CRC32C, &bio);
                if (brc != STFS_OK) {
                    return brc;
                }
                rd->bidx = rd->cur_index;
                rd->bcnt = take;
#ifdef STFS_DBG_IO_BANDS
                if (g_stfs_dbg_win_n < 64u) {
                    g_stfs_dbg_win[g_stfs_dbg_win_n][0] = (unsigned long long)rd->cur_index;
                    g_stfs_dbg_win[g_stfs_dbg_win_n][1] = (unsigned long long)rd->bidx;
                    g_stfs_dbg_win[g_stfs_dbg_win_n][2] = (unsigned long long)rd->bcnt;
                    g_stfs_dbg_win[g_stfs_dbg_win_n][3] = (unsigned long long)take;
                    g_stfs_dbg_win_n++;
                }
#endif
                stfs_meta_ctx_i(rd->ctx)->stats.file_batch_reads += 1u;
                stfs_meta_dbg_batch_rd_n = stfs_meta_ctx_i(rd->ctx)->stats.file_batch_reads;   /* task-84 取证镜像 */
            }
        }
        if (rd->bcnt != 0u && rd->cur_index >= rd->bidx &&
            rd->cur_index < (rd->bidx + rd->bcnt)) {
            const uint8_t *srcp = rd->bbuf +
                                  (size_t)(rd->cur_index - rd->bidx) * (size_t)pv +
                                  (size_t)STFS_META_FILE_BLOCKHEAD_BYTES + (size_t)off_in_blk;
#ifdef STFS_DBG_IO_BANDS
            g_stfs_dbg_rr_win++;
#endif
            (void)memcpy(dst, srcp, (size_t)len);
            return STFS_OK;
        }
    }
#ifdef STFS_DBG_IO_BANDS
    g_stfs_dbg_rr_fb++;
#endif
    return file_block_io(rd->ctx, rd->cur_blk,
                         STFS_META_FILE_BLOCKHEAD_BYTES + (uint32_t)(off - rd->cur_off), len, dst,
                         NULL, (uint32_t)STFS_VERIFY_CRC32C);
}

/**
 * ★ I4（稀疏）：`[off, off+len)` 在**旧版本**里是否**必然读 0**（不需要读盘就能断定）。
 *
 * 只有两种情形能把"旧字节全 0"变成**可判定的事实**：
 *   ① 完全越过旧数据长度（从未写过的区段 ⇒ 结构性 0，与写路径的「空洞补 0」同一语义）；
 *   ② 完全落在**旧洞段**内（老洞仍是洞 ⇒ 读出必为 0）。
 * 其它一律返回 0 = **判不了**：旧**数据块**里的字节要读一遍才知道，而"为判零把整个旧文件读一遍"
 *   等于让一次覆盖写变成整文件读 —— 代价与收益不成比例（如实登记在 FREEZE §D-5）。
 * 载荷内单块（mode 0）与 pack 成员（mode 3）的数据是**实体字节**（没有洞表示）⇒ 同一取向下判不了。
 *
 * @param data_len 旧版本的**权威长度**（普通文件 = `old_size`；pack 成员 = 行 `data_len`）
 */
static uint32_t file_reader_range_known_zero(file_reader_t *rd, uint64_t off, uint64_t len,
                                             uint64_t data_len)
{
    uint64_t b0;
    uint64_t b1;

    if (len == 0u) {
        return 1u;
    }
    if (off >= data_len) {
        return 1u;                        /* ① 越过旧 EOF */
    }
    if (off + len > data_len) {
        return 0u;                        /* 跨过 EOF 边界的混合段 ⇒ 判不了（安全方向） */
    }
    if (rd->mode != 2u) {
        return 0u;                        /* mode 0/3：实体字节，没有洞表示 */
    }
    if (rd->cap == 0u) { return 0u; }
    b0 = off / (uint64_t)rd->cap;
    b1 = (off + len - 1u) / (uint64_t)rd->cap;
    /*
     * ★2026-12-21（流式）：不再扫整张内存段表 —— 用一个只进不退的判零游标按块号找段。
     *   调用点按块序扫描（块循环先判零、再定位），故摊还 O(分片数)；遇回退就从头重开。
     *   洞段没有簇号；整段必须落在同一个洞段内（段表已把相邻洞并成一段）。
     */
    if (rd->hole_valid == 0u || b0 < rd->hole_blk0) {
        file_map_stream_init(&rd->hole_st, rd->ctx, rd->map_blk, rd->map_block_count);
        rd->hole_blk0 = 0u;
        rd->hole_valid = 0u;
        rd->hole_first = 0u;
        rd->hole_len = 0u;
    }
    for (;;) {
        uint32_t has = 0u;
        stfs_cluster_t rf = 0u;
        uint32_t rl = 0u;
        stfs_status_t rc;

        if (rd->hole_valid == 0u) {
            rc = file_map_stream_next(&rd->hole_st, &rf, &rl, &has);
            if (rc != STFS_OK || has == 0u) {
                return 0u;                /* 读不出/越出段表 ⇒ 判不了（安全方向） */
            }
            rd->hole_first = rf;
            rd->hole_len = rl;
            rd->hole_valid = 1u;
        }
        if (b0 < rd->hole_blk0 + (uint64_t)rd->hole_len) {
            break;
        }
        rd->hole_blk0 += (uint64_t)rd->hole_len;
        rd->hole_valid = 0u;
    }
    if (file_run_is_hole(rd->hole_first) == 0u) {
        return 0u;                        /* 旧**数据**段：判不了 */
    }
    return (b1 < rd->hole_blk0 + (uint64_t)rd->hole_len) ? 1u : 0u;   /* ② 整段落在本洞段内 */
}

/**
 * ★ I4（稀疏）：**第 k 个数据块在新版本里是不是洞**（本文件唯一判定点）。
 *
 * 三条判据（`hole_mode` 决定允许到哪一步）：
 *   ① 与本次写区间相交的字节：`FILE_HOLE_CREATE` 下必须**真的全 0**（看调用方缓冲）；
 *      `FILE_HOLE_PRESERVE` 下**写到的块一律不造洞**（保留旧洞的能力不含"把新写的 0 变成洞"）；
 *   ② 与本次写区间不相交的字节：必须是`file_reader_range_known_zero()`能断定的旧零；
 *   ③ `FILE_HOLE_NONE` / `used == 0` ⇒ 恒不是洞（逐字旧行为：满簇分配）。
 *
 * 为什么"判定"与"分配"必须同一粒度：判零粒度 = 块（见文件顶部 §I4 的说明），而分配单位
 *   就是块 ⇒ 每个块只有"要一个簇 / 不要簇"两态，不存在第三种账。
 */
static uint32_t file_block_is_hole(uint32_t hole_mode, file_reader_t *rd, uint64_t block_off,
                                   uint32_t used, uint64_t write_off, const uint8_t *write_base,
                                   uint64_t write_len, uint64_t old_size)
{
    const uint64_t bend = block_off + (uint64_t)used;
    const uint64_t wend = write_off + write_len;
    uint64_t in0 = block_off;
    uint64_t in1 = block_off;

    if (hole_mode == (uint32_t)FILE_HOLE_NONE || used == 0u || rd == NULL) {
        return 0u;                        /* ③ */
    }
    if (write_len != 0u) {
        in0 = (block_off > write_off) ? block_off : write_off;
        in1 = (bend < wend) ? bend : wend;
        if (in0 > bend) { in0 = bend; }   /* 本块整体在写区间之前 ⇒ 没有覆盖段 */
        if (in1 > bend) { in1 = bend; }
        if (in1 < in0) { in1 = in0; }
    }
    if (in1 > in0) {
        if (hole_mode == (uint32_t)FILE_HOLE_PRESERVE) {
            return 0u;                    /* ① PRESERVE：写到的块不造新洞 */
        }
        if (file_buf_all_zero(write_base + (size_t)(in0 - write_off),
                              (uint32_t)(in1 - in0)) == 0u) {
            return 0u;                    /* ① 写区间里的字节有非零 */
        }
    }
    if (in0 > block_off &&
        file_reader_range_known_zero(rd, block_off, in0 - block_off, old_size) == 0u) {
        return 0u;                        /* ② 前段（写区间之前）旧字节判不了 */
    }
    if (bend > in1 &&
        file_reader_range_known_zero(rd, in1, bend - in1, old_size) == 0u) {
        return 0u;                        /* ② 后段（写区间之后）旧字节判不了 */
    }
    return 1u;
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

/* ★2026-12-21（拆 256 段内存墙）：原 `FILE_CHAIN_MAX_SEGS=256` 及其编译期耦合断言已删除 ——
 *   段表不再进定长数组（读侧流式游标 / 写侧流式发射器 / 段日志按调用方工作区分块）。
 *   段数上界只剩盘空间（与 `block_count` u32 计数域）。 */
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
/* ==========================================================================
 * F1.1b §1.4-2（2026-12-16）：文件数据/映射簇的统一持有/释放入口
 * ==========================================================================
 * 改前：`file_chain_release_segs` / `file_map_chain_release` 直接
 *   `stfs_meta_object_free()` —— 快照存在时也照还（Q4 实测：重写 9000 B 的
 *   大文件后宿主 free +4 簇，而快照仍持有旧数据/旧映射）⇒ 旧簇会被下一次分配复用。
 * 现在分三类：
 *   · `file_hold_extent`      —— 新分配的数据/映射簇在**分配成功时** retain 一条边
 *                               （与 mount 重建的"每个 extent 有 1 条来自其对象的边"同口径）；
 *   · `file_free_new_extent`  —— 未提交新簇的失败回收：引用计数开着 ⇒ release→0 再 free+reap；
 *                               关着 ⇒ 逐字旧行为（直接 free，不受快照门影响——它们尚未被引用）；
 *   · `file_free_old_extent`  —— 旧版本回收：引用计数开着 ⇒ 只减边，refs 归 0 才 free+reap；
 *                               关着但**有快照** ⇒ 只记 orphan（与 cow.c / dir.c 同一冻结纪律）；
 *                               其它 ⇒ 逐字旧行为（直接 free）。
 * 释放失败（记账不一致）一律**不释放簇**，记 orphan（宁可泄漏，绝不提前放）。
 */
static stfs_status_t file_hold_extent(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                      uint32_t count)
{
    if (stfs_meta_refcount_enabled(ctx) == 0u) {
        return STFS_OK;
    }
    return stfs_meta_refcount_retain_edge(ctx, first, count);
}

static void file_orphan_note(stfs_meta_context_t *ctx, uint32_t count, uint32_t is_map)
{
    stfs_meta_ctx_i(ctx)->stats.orphan_clusters += count;
    if (is_map != 0u) {
        g_stfs_dbg_orphan_file_map += count;
    } else {
        g_stfs_dbg_orphan_file_data += count;
    }
}

static void file_free_counted_extent(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                     uint32_t count, uint32_t old_version, uint32_t is_map)
{
    if (stfs_meta_refcount_enabled(ctx) != 0u) {
        uint32_t refs = 1u;
        stfs_status_t rc = stfs_meta_refcount_release_edge(ctx, first, count, &refs);

        if (rc != STFS_OK) {
            file_orphan_note(ctx, count, is_map);
            return;
        }
        if (refs != 0u) {
            return;   /* 快照 / 克隆仍持有这一版：只减计数，不还簇 */
        }
        rc = stfs_meta_object_free(ctx, first, count);
        if (rc == STFS_OK) {
            (void)stfs_meta_refc_reap(&stfs_meta_ctx_i(ctx)->refcount, first, count);
        } else if (rc != STFS_ERR_NOT_SUPPORTED) {
            file_orphan_note(ctx, count, is_map);
        }
        return;
    }
    if (old_version != 0u && stfs_meta_has_snapshots(ctx) != 0u) {
        file_orphan_note(ctx, count, is_map);   /* 无计数可用：保守冻结（可见） */
        return;
    }
    (void)stfs_meta_object_free(ctx, first, count);
}

static void file_free_new_extent(stfs_meta_context_t *ctx, stfs_cluster_t first, uint32_t count)
{
    file_free_counted_extent(ctx, first, count, 0u, 0u);
}

static void file_free_old_extent(stfs_meta_context_t *ctx, stfs_cluster_t first, uint32_t count)
{
    file_free_counted_extent(ctx, first, count, 1u, 0u);
}

static void file_free_old_map_extent(stfs_meta_context_t *ctx, stfs_cluster_t first, uint32_t count)
{
    file_free_counted_extent(ctx, first, count, 1u, 1u);
}

static void file_chain_release_segs(stfs_meta_context_t *ctx, const file_chain_seg_t *segs,
                                    uint32_t nseg)
{
    uint32_t i;

    for (i = 0u; i < nseg; i++) {
        if (segs[i].count != 0u && file_cluster_ok(ctx, segs[i].first) != 0u) {
            file_free_new_extent(ctx, segs[i].first, segs[i].count);
        }
    }
}

/*
 * ★2026-12-21（拆 256 段内存墙）：**段日志**（file_extent_log_t）—— 申请到的增量簇段按序记在
 *   工作区分块链表里（块 = 4096 B = 255 段），不再写死 256 段的调用方数组。内存上限只由
 *   调用方提供的工作区大小决定（128 KiB 工作区可容 ~8000 段；卷上段数本身由盘空间决定）。
 *   块从工作区按需申请（stfs_meta_work_acquire），函数出口由外层 mark 复位回收。
 */
#define FILE_EXTENT_LOG_CHUNK_SEGS 255u
typedef struct file_extent_chunk {
    struct file_extent_chunk *next;
    uint32_t n;
    uint32_t pad;
    file_chain_seg_t segs[FILE_EXTENT_LOG_CHUNK_SEGS];
} file_extent_chunk_t;

typedef struct file_extent_log {
    stfs_meta_context_t *ctx;
    file_extent_chunk_t *head;
    file_extent_chunk_t *tail;
    uint32_t total;
} file_extent_log_t;

static void file_extent_log_init(file_extent_log_t *log, stfs_meta_context_t *ctx)
{
    memset(log, 0, sizeof(*log));
    log->ctx = ctx;
}

static int file_extent_log_add(void *user, stfs_cluster_t first, uint32_t count)
{
    file_extent_log_t *log = (file_extent_log_t *)user;
    file_extent_chunk_t *c;

    if (count == 0u) { return 1; }
    c = log->tail;
    if (c == NULL || c->n >= FILE_EXTENT_LOG_CHUNK_SEGS) {
        c = (file_extent_chunk_t *)stfs_meta_work_acquire(log->ctx, (uint32_t)sizeof(*c));
        if (c == NULL) { return 0; }
        memset(c, 0, sizeof(*c));
        if (log->head == NULL) { log->head = c; } else { log->tail->next = c; }
        log->tail = c;
    }
    c->segs[c->n].first = first;
    c->segs[c->n].count = count;
    c->n += 1u;
    log->total += 1u;
    return 1;
}

static void file_extent_log_release_all(file_extent_log_t *log)
{
    file_extent_chunk_t *c = log->head;

    while (c != NULL) {
        file_chain_release_segs(log->ctx, c->segs, c->n);
        c = c->next;
    }
    log->head = NULL;
    log->tail = NULL;
    log->total = 0u;
}

static void file_extent_log_release_cb(void *user)
{
    file_extent_log_release_all((file_extent_log_t *)user);
}

/* H-27：组内提交成功后登记回滚撤销（只登记新分配簇；成功关闭丢弃、回滚时归还）。 */
static void file_cg_undo_extents(stfs_meta_context_t *ctx, const file_extent_log_t *log)
{
    const file_extent_chunk_t *c;
    uint32_t i;

    if (ctx == NULL || log == NULL || stfs_meta_cg_pending(ctx) == 0u) { return; }
    for (c = log->head; c != NULL; c = c->next) {
        for (i = 0u; i < c->n; i++) {
            (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_EXTENT,
                                        (uint64_t)c->segs[i].first, (uint64_t)c->segs[i].count, 0u, 0u);
        }
    }
}

typedef struct file_extent_cursor {
    file_extent_chunk_t *c;
    uint32_t i;
    uint32_t rem;
    stfs_cluster_t next_cluster;
} file_extent_cursor_t;

static void file_extent_cursor_init(file_extent_cursor_t *cur, const file_extent_log_t *log)
{
    memset(cur, 0, sizeof(*cur));
    cur->c = log->head;
}

static uint32_t file_extent_cursor_next_seg(file_extent_cursor_t *cur,
                                            stfs_cluster_t *first, uint32_t *count)
{
    while (cur->c != NULL && cur->i >= cur->c->n) {
        cur->c = cur->c->next;
        cur->i = 0u;
    }
    if (cur->c == NULL) { return 0u; }
    *first = cur->c->segs[cur->i].first;
    *count = cur->c->segs[cur->i].count;
    cur->i += 1u;
    return 1u;
}

static uint32_t file_extent_cursor_take(file_extent_cursor_t *cur, stfs_cluster_t *out)
{
    if (cur->rem == 0u) {
        uint32_t count = 0u;

        if (file_extent_cursor_next_seg(cur, &cur->next_cluster, &count) == 0u) { return 0u; }
        cur->rem = count;
    }
    *out = cur->next_cluster;
    cur->next_cluster += 1u;
    cur->rem -= 1u;
    return 1u;
}

/*
 * ★2026-12-21（拆 256 段内存墙）：**块序段日志**（整链重排的输出段表）——
 *   与 extent_log 同形（4 KiB 块 = 255 段，从调用方工作区按需申请），但按**块序**追加并按邻接合并
 *   （洞+洞、数据物理紧邻）。段数上限只由调用方工作区决定；不再有 `[256]` 固定数组。
 */
typedef struct file_chain_seg_chunk {
    struct file_chain_seg_chunk *next;
    uint32_t n;
    uint32_t pad;
    file_chain_seg_t segs[255u];
} file_chain_seg_chunk_t;

typedef struct file_chain_seg_log {
    stfs_meta_context_t *ctx;
    file_chain_seg_chunk_t *head;
    file_chain_seg_chunk_t *tail;
    uint32_t total;
} file_chain_seg_log_t;

typedef struct file_chain_seg_cursor {
    file_chain_seg_chunk_t *c;
    uint32_t i;
} file_chain_seg_cursor_t;

static void file_chain_seg_log_init(file_chain_seg_log_t *log, stfs_meta_context_t *ctx)
{
    memset(log, 0, sizeof(*log));
    log->ctx = ctx;
}

static uint32_t file_chain_seg_log_push(file_chain_seg_log_t *log, stfs_cluster_t f, uint32_t c)
{
    file_chain_seg_t *last = NULL;

    if (c == 0u) { return 1u; }
    if (log->tail != NULL && log->tail->n != 0u) {
        last = &log->tail->segs[log->tail->n - 1u];
        if (file_run_is_hole(last->first) != 0u && file_run_is_hole(f) != 0u) {
            last->count += c;
            return 1u;
        }
        if (file_run_is_hole(last->first) == 0u && file_run_is_hole(f) == 0u &&
            last->first + last->count == f) {
            last->count += c;
            return 1u;
        }
    }
    if (log->tail == NULL || log->tail->n >= 255u) {
        file_chain_seg_chunk_t *ch = (file_chain_seg_chunk_t *)stfs_meta_work_acquire(
            log->ctx, (uint32_t)sizeof(*ch));

        if (ch == NULL) { return 0u; }
        memset(ch, 0, sizeof(*ch));
        if (log->head == NULL) { log->head = ch; } else { log->tail->next = ch; }
        log->tail = ch;
    }
    log->tail->segs[log->tail->n].first = f;
    log->tail->segs[log->tail->n].count = c;
    log->tail->n += 1u;
    log->total += 1u;
    return 1u;
}

static void file_chain_seg_cursor_init(file_chain_seg_cursor_t *cur, const file_chain_seg_log_t *log)
{
    memset(cur, 0, sizeof(*cur));
    cur->c = log->head;
}

static uint32_t file_chain_seg_cursor_next(file_chain_seg_cursor_t *cur,
                                           stfs_cluster_t *first, uint32_t *count)
{
    while (cur->c != NULL && cur->i >= cur->c->n) {
        cur->c = cur->c->next;
        cur->i = 0u;
    }
    if (cur->c == NULL) { return 0u; }
    *first = cur->c->segs[cur->i].first;
    *count = cur->c->segs[cur->i].count;
    cur->i += 1u;
    return 1u;
}

/* 分配 sink：同一套「连续优先 + 几何退化」循环（唯一实现），落点由 sink 决定（定长数组 / 段日志）。 */
typedef struct file_alloc_sink {
    int (*add)(void *user, stfs_cluster_t first, uint32_t count);
    void (*release_all)(void *user);
    void *user;
} file_alloc_sink_t;

static stfs_status_t file_alloc_blocks_sink(stfs_meta_context_t *ctx, uint32_t nblocks,
                                            const file_alloc_sink_t *sink,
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
        if (rc == STFS_OK) {
            rc = file_hold_extent(ctx, c, ask);
            if (rc != STFS_OK) {
                (void)stfs_meta_object_free(ctx, c, ask);
                sink->release_all(sink->user);
                return rc;
            }
        }
#ifdef STFS_META_TRACE_CORRUPT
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
                sink->release_all(sink->user);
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
        if (sink->add(sink->user, c, ask) == 0) {
            /* 记账放不下（调用方内存不足）⇒ 归还本段并如实失败（绝不"漏记一段"→ 泄漏） */
            file_free_new_extent(ctx, c, ask);
            sink->release_all(sink->user);
            return STFS_ERR_NO_SPACE;
        }
        nseg += 1u;
        got_blocks += ask;
    }
    if (got_blocks < nblocks) {
        sink->release_all(sink->user);
        return STFS_ERR_NO_SPACE;
    }
    *out_nseg = nseg;
    *out_got = got_blocks;
    return STFS_OK;
}

typedef struct file_array_sink {
    stfs_meta_context_t *ctx;
    file_chain_seg_t *segs;
    uint32_t cap;
    uint32_t n;
} file_array_sink_t;

static int file_array_sink_add(void *user, stfs_cluster_t first, uint32_t count)
{
    file_array_sink_t *s = (file_array_sink_t *)user;

    if (s->n >= s->cap) { return 0; }
    s->segs[s->n].first = first;
    s->segs[s->n].count = count;
    s->n += 1u;
    return 1;
}

static void file_array_sink_release_cb(void *user)
{
    file_array_sink_t *s = (file_array_sink_t *)user;

    file_chain_release_segs(s->ctx, s->segs, s->n);
}

/**
 * 申请 `nblocks` 个**连续优先**的增量簇，并把落点记成调用方定长数组（兼容既有调用点）。
 *   ★2026-12-21：核心循环抽到 file_alloc_blocks_sink（与段日志同一实现，不再有第二套退化策略）；
 *   容量不够返回 NO_SPACE 前已归还全部已申请簇（旧语义逐字不变）。
 */
static stfs_status_t file_alloc_blocks(stfs_meta_context_t *ctx, uint32_t nblocks,
                                       file_chain_seg_t *segs, uint32_t seg_cap,
                                       uint32_t *out_nseg, uint32_t *out_got)
{
    file_array_sink_t s;
    file_alloc_sink_t sink;
    stfs_status_t rc;

    memset(&s, 0, sizeof(s));
    s.ctx = ctx;
    s.segs = segs;
    s.cap = seg_cap;
    sink.add = file_array_sink_add;
    sink.release_all = file_array_sink_release_cb;
    sink.user = &s;
    rc = file_alloc_blocks_sink(ctx, nblocks, &sink, out_nseg, out_got);
    return rc;
}

static stfs_status_t file_alloc_blocks_log(stfs_meta_context_t *ctx, uint32_t nblocks,
                                           file_extent_log_t *log,
                                           uint32_t *out_nseg, uint32_t *out_got)
{
    file_alloc_sink_t sink;

    sink.add = file_extent_log_add;
    sink.release_all = file_extent_log_release_cb;
    sink.user = log;
    return file_alloc_blocks_sink(ctx, nblocks, &sink, out_nseg, out_got);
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
 *   ⇒ ★2026-12-21：块序输出写进调用方**段日志**（`map_log`，工作区分块、无段数常量上限）；
 *     整链重排随后流式喂给映射发射器（每 128 段切一个映射分片）。
 *
 * 返回 `STFS_OK` 时 `*out_first`/`*out_count` 是链入口与块数；失败时**本函数负责**把
 * 自己申请过的簇全部归还（调用方零回收负担）。
 */
typedef struct file_chain_write_work {
    file_extent_log_t alloc;     /* 本次申请的增量簇（段日志；工作区按需分块，无固定段数上限） */
    file_extent_cursor_t ec;     /* 写块时按块序取簇 */
    /* 2026-12-21 hot-stack：批写块头数组从 impl 栈移入工作区（原栈帧 1512B）。 */
    uint8_t heads[FILE_IO_BATCH_MAX * STFS_META_FILE_BLOCKHEAD_BYTES];
} file_chain_write_work_t;

/* 输出段表进入调用方的**块序段日志**（`map_log`，工作区分块、无 256 段上限）；
 *   本函数工作区 `ws` 由调用方（整链重排工作区）提供，不自行申请/复位（段日志块要随它存活）。 */
static stfs_status_t file_chain_write(stfs_meta_context_t *ctx, uint64_t new_size,
                                      uint64_t write_off, const uint8_t *write_base,
                                      uint64_t write_len, uint64_t old_size, uint32_t hole_mode,
                                      file_reader_t *rd,
                                      stfs_cluster_t *out_first, uint32_t *out_count,
                                      file_chain_seg_log_t *map_log, file_chain_write_work_t *ws);

/* 段表归并：输入按 `first` 升序的位置段（first/count 同下标），**原地**压紧并合并
 * 物理紧邻段，返回合并后段数。就地安全：写下标 w ≤ 读下标 i。
 * 单遍实现——旧实现拿 `mi-1` 比较，A+B 合并后第三段 C 再紧邻 B 时会比对已被清零的槽
 * ⇒ 漏合并 ⇒ 输出仍相邻 ⇒ 位图/链交叉校验误判 CORRUPT。
 *
 * ★ I4（稀疏，2026-12-15）：**洞段（first == STFS_CLUSTER_NONE）的归并规则与数据段不同** ——
 *   · 洞 + 洞 ⇒ 合并（洞没有簇号，两段相邻的洞在位置上无差别；不合并会让段表不是最简形态）；
 *   · 洞 + 数据 ⇒ **绝不合并**。旧实现只比 `first[w-1] + count[w-1] == first[i]`：
 *     洞段 first = UINT64_MAX，加 count 会**回绕**，理论上能与某个小簇号相等 ⇒ 把洞吃进数据段
 *     （或反之）⇒ 洞"消失"并且 cluster_count 说谎。这条判断必须显式分成两支，不许靠算术巧合。 */
uint32_t stfs_meta_map_merge_adjacent(stfs_cluster_t *first, uint32_t *count, uint32_t nseg)
{
    uint32_t i;
    uint32_t w = 0u;

    if (first == NULL || count == NULL) {
        return 0u;
    }
    for (i = 0u; i < nseg; i++) {
        if (w > 0u && file_run_is_hole(first[w - 1u]) != 0u && file_run_is_hole(first[i]) != 0u) {
            count[w - 1u] += count[i];      /* 洞+洞 ⇒ 并成一个洞段 */
        } else if (w > 0u && file_run_is_hole(first[w - 1u]) == 0u &&
                   file_run_is_hole(first[i]) == 0u &&
                   first[w - 1u] + count[w - 1u] == first[i]) {
            count[w - 1u] += count[i];      /* 数据+数据且物理紧邻 ⇒ 并入上一段（位置为权威） */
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
                                      uint64_t write_len, uint64_t old_size, uint32_t hole_mode,
                                      file_reader_t *rd,
                                      stfs_cluster_t *out_first, uint32_t *out_count,
                                      file_chain_seg_log_t *map_log, file_chain_write_work_t *ws)
{

    uint32_t cap = file_block_cap(ctx);
    uint64_t blocks64;
    uint32_t nblocks;
    uint32_t ndata = 0u;                        /* 真正要分配簇的块数（nblocks − 洞块数） */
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

    if (map_log == NULL || out_first == NULL || out_count == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    stfs_debug_site = "chain-enter";
    file_extent_log_init(&ws->alloc, ctx);
    /* ---- ① 判零（稀疏）：先算**真实需要几个簇**，再按这个数量申请 ------------ */
    /*
     * ★ I4（稀疏）：判零粒度 = 块（见文件顶部 §I4 的完整理由）。顺序必须是"先判零、后申请"：
     *   申请量等于真实需要的簇数，否则"洞不占簇"就只是嘴上说说（`alloc_bytes`／卷用量照旧涨）。
     *   `hole_mode == FILE_HOLE_NONE`（sparse=0 且旧版本无洞）或 `STFS_META_SPARSE_DETECT=0` 时
     *   `ndata == nblocks` ⇒ 分配量与改前**逐字相同**（这是"非稀疏回归"的锚点）。
     * 代价如实：判零要看一遍写缓冲（纯内存扫描），而申请必须走在写之前 ⇒ 扫描做两次
     *   （一次数簇、一次定位）。两次都不碰设备，与一次设备写不在同一量级。
     */
    {
        uint32_t kk;
        uint64_t boff2 = 0u;

        ndata = 0u;
        for (kk = 0u; kk < nblocks; kk++, boff2 += (uint64_t)cap) {
            uint64_t remain2 = new_size - boff2;
            uint32_t used2 = (uint32_t)((remain2 > (uint64_t)cap) ? (uint64_t)cap : remain2);

            if (file_block_is_hole(hole_mode, rd, boff2, used2, write_off, write_base, write_len,
                                   old_size) == 0u) {
                ndata += 1u;
            }
        }
    }
    /* ---- ② 整块连续申请优先：一次要够 `ndata` 簇 ------------------------- */
    /*
     * 申请与退化策略是**唯一实现**（`file_alloc_blocks`）：R1b 纯追加快路申请**增量**簇时
     * 走的是同一段代码 ⇒ "连续优先 / 几何退化 / 有界试探"三条纪律不会在两处漂移 ✓。
     * 失败时该函数已把申请过的簇全部归还，故这里直接上浮。
     */
    stfs_debug_site = "chain-alloc";
    stfs_debug_chain_ndata = ndata;
    stfs_debug_chain_nseg = nseg;
    rc = file_alloc_blocks_log(ctx, ndata, &ws->alloc, &nseg, &got_blocks);
    stfs_debug_chain_nseg = nseg;
    if (rc != STFS_OK) {
        return rc;
    }
    if (got_blocks != ndata) {
        /* 记账与请求量不一致（`file_alloc_blocks` 的契约是"成功即全拿到"）⇒ 不猜，回收后失败 */
        file_extent_log_release_all(&ws->alloc);
        return STFS_ERR_NO_SPACE;
    }
    file_extent_cursor_init(&ws->ec, &ws->alloc);
    /* `first` 在段表建完之后由**段表首段**给出（块 0 是洞时它 == `STFS_CLUSTER_NONE`，
     * 与 `file_map_validate()` 判据①「头 first_blk == 段表 first[0]」同一口径）。 */
    first = 0u;

    /* ---- ③ 逐块写最终块头 + 数据（**块序**驱动；洞块不占簇、不写盘） ---------------- */
    stfs_debug_site = "chain-write";
    {
        uint32_t k = 0u;                          /* 全局块号（段表顺序 = 块序） */
        /*
         * 批写的块头数组：**覆盖批写**（本段连续、整块被调用方缓冲完整覆盖）与 **A 档旧内容
         * 合并写**（本段连续、整块不与写区间相交）**共用同一块**。为什么不各自声明一块：
         * 两个数组会同时留在同一个栈帧里（各 32 × 16 = 512 B），而本函数的栈预算已经由
         * `file_append_fast_impl` 的 2 KiB 判据逼到边（见 FILE_IO_BATCH_MAX 的说明）——
         * 同一时刻只会走其中一条分支，共用是零代价的。
         */
        while (k < nblocks) {
            const uint64_t boff_k = (uint64_t)k * (uint64_t)cap;
            const uint64_t remain_k = new_size - boff_k;
            const uint32_t used =
                (uint32_t)((remain_k > (uint64_t)cap) ? (uint64_t)cap : remain_k);
            stfs_cluster_t cur;

            /*
             * ★ I4（稀疏）：**洞块** —— 不分配簇、不写任何字节，只在段表里记一段
             *   （`first = STFS_CLUSTER_NONE`）。它**不消耗**分配游标 `si/j`：洞没有簇。
             *   块内数据区读出为 0 由读路径保证（`file_reader_read` 的 `cur_hole` 分支），
             *   这里一个字节都不落盘 ⇒ 掉电也不会读到"旧簇的残字节"。
             */
            if (file_block_is_hole(hole_mode, rd, boff_k, used, write_off, write_base, write_len,
                                   old_size) != 0u) {
                if (file_chain_seg_log_push(map_log, (stfs_cluster_t)STFS_CLUSTER_NONE, 1u) == 0u) {
                    file_extent_log_release_all(&ws->alloc);
                    return STFS_ERR_NO_SPACE;   /* 段表装不下 ⇒ 如实失败（绝不静默丢段） */
                }
                k += 1u;
                continue;
            }
            /* 数据块：从分配段日志里按块序取下一个簇（段内物理连续 ⇒ 连续性优先仍然成立） */
            if (file_extent_cursor_take(&ws->ec, &cur) == 0u) {
                /* 分配记账不够（两次判零扫描不一致 / `file_alloc_blocks` 违约）⇒ 不猜，回收后失败 */
                file_extent_log_release_all(&ws->alloc);
                return STFS_ERR_NO_SPACE;
            }
            if (k == 0u) { stfs_debug_chain_first = (unsigned long long)cur; }
            if (file_chain_seg_log_push(map_log, cur, 1u) == 0u) {
                file_extent_log_release_all(&ws->alloc);
                return STFS_ERR_NO_SPACE;
            }

                /*
                 * ★ T12：v2 布局 —— **不再计算也不写入 next** ✓（"下一块在哪"只由映射回答）。
                 *   末块标记照旧写（它是 `flags` 位，v2 读路径不当判据用，但保留给诊断/人类读盘 ✓）。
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
                        uint32_t chunk = 1u + ws->ec.rem;
                        uint32_t t;
                        stfs_st_io_result_t bres;

                        if (chunk > maxb) { chunk = maxb; }
                        for (t = 0u; t < chunk; t++) {
                            uint64_t b2 = ((uint64_t)k + (uint64_t)t) * (uint64_t)cap;
                            uint64_t rem2 = new_size - b2;
                            uint32_t u2 = (rem2 > (uint64_t)cap) ? cap : (uint32_t)rem2;
                            /* ★ I4：**批内遇到洞就截断** —— 洞块没有簇，后面的块就算物理连续也不能并进本笔设备写 */
                            if (u2 != cap || b2 < write_off || b2 + (uint64_t)u2 > wend ||
                                file_block_is_hole(hole_mode, rd, b2, u2, write_off, write_base,
                                                   write_len, old_size) != 0u) {
                                chunk = t;
                                break;
                            }
                            file_blockhead_put(ws->heads + (size_t)t * STFS_META_FILE_BLOCKHEAD_BYTES,
                                               FILE_BH_V2, 0u, cap,
                                               ((k + t + 1u) == nblocks)
                                                   ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                        }
                        memset(&bres, 0, sizeof(bres));
                        bres.struct_size = (uint32_t)sizeof(bres);
                        if (chunk >= 2u) { stfs_meta_dbg_fill_merge_n++; stfs_meta_dbg_merge_clu = (unsigned long long)cur; }
                        if (chunk >= 2u &&
                            stfs_st_write_clusters_headed(ctx->storage_handle, cur, chunk,
                                                          ws->heads,
                                                          (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                          write_base + (size_t)(boff - write_off),
                                                          cap, ctx->io_scratch,
                                                          ctx->io_scratch_bytes,
                                                          (uint32_t)STFS_ST_PURPOSE_NORMAL, &bres) == STFS_OK) {
                            /* ★ I4：批写一次覆盖 chunk 块 ⇒ 段表也要记 chunk 个簇（cur 已记过 1 个） */
                            if (file_chain_seg_log_push(map_log, cur + 1u, chunk - 1u) == 0u) {
                                file_extent_log_release_all(&ws->alloc);
                                return STFS_ERR_NO_SPACE;
                            }
                            for (t = 1u; t < chunk; t++) {
                                stfs_cluster_t tmpc = 0u;
                                if (file_extent_cursor_take(&ws->ec, &tmpc) == 0u) {
                                    file_extent_log_release_all(&ws->alloc);
                                    return STFS_ERR_NO_SPACE;
                                }
                            }
                            k += chunk;
                            continue;
                        }
                    }
                }
                /*
                 * ★A 档（2026-12-14，判据③ 写放大双轨）：**拷贝侧纯旧内容块的合并写**。
                 *
                 * 改前：本块的数据区若**不与本次写区间相交**（纯旧内容），走 `file_block_fill` ⇒
                 *   每块一笔设备写（`[块头][整块数据]`）。整链重排下就是每块一笔 —— 这就是
                 *   「4 KiB 覆盖进 8 MiB」那 2,069 笔设备写的来源。
                 * 改后：把**连续 n 个满块**的旧内容读进一块大缓冲的 datas 段、组 heads，**一笔**写
                 *   （`stfs_st_write_clusters_headed`；128 KiB 的 io_scratch ⇒ n = 16 簇）。
                 *
                 * 缓冲怎么来（**不新增任何分配**）：30 的契约只要求 datas 与 staging **不重叠**
                 *   （storage.h:685：`staging_len >= n * cluster_bytes`），**不要求两块 malloc** ⇒
                 *   一块 io_scratch 切两段完全合法：
                 *     datas   = io_scratch + 0
                 *     staging = io_scratch + n * stride     （stride = align_up(cap, cs) = 一整簇）
                 *   每簇要 cap（datas）+ clu_bytes（staging）⇒
                 *     n_max = io_scratch_bytes / (2 * stride)
                 *   ⚠️ **这一格不能复用下面覆盖批写的 `maxb = io_scratch_bytes / clu_bytes`**：
                 *     那个算的是「只要 staging」的覆盖批写（数据直接从调用方缓冲取），拷贝侧两段都要
                 *     ⇒ 128 KiB 下是 **16** 而不是 32。写错这一格就会越界写（staging 压到 datas 上）。
                 *
                 * ★不变式（datas/staging 分两段的安全前提；动这里之前先读完这一条）：
                 *   **块循环体内 io_scratch 归本层的批写分支独占**。循环体内会发生的每一次回调都不碰它：
                 *     · `file_block_fill` → 组装缓冲走**工作区**（`stfs_meta_work_acquire`，stage_memory）；
                 *     · `file_block_io` → 30 自己的 `cluster_scratch`；
                 *     · `file_reader_read` → 同上（批读缓冲 `rd->bbuf` 只在 `stfs_meta_file_read` 里挂，
                 *       写路径恒为 NULL —— file.c:5790）。
                 *   唯一会把 io_scratch 当「整簇解析缓冲」的是 `file_map_shard_read`（file.c:3859，
                 *   `pl = ctx->io_scratch`）；它只在映射装载/遍历路径（`file_map_iter_next` /
                 *   `file_map_emit_abort`）里被调，**不在本循环体内**。⇒ 将来谁在本循环里加一次映射读，
                 *   就会**静默踩坏 datas**（先读后写：写下去的是别人的字节）。
                 */
#if STFS_META_WRITE_MERGE
                if (used == cap && ctx->io_scratch != NULL) {
                    const uint64_t boff0 = (uint64_t)k * (uint64_t)cap;
                    const uint64_t wend0 = write_off + write_len;
                    const uint32_t clu_bytes0 =
                        ctx->payload_bytes + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;

                    /* 纯旧内容 = 本块数据区与本次写区间**不相交**（相交的块走上面覆盖批写/下面单块） */
                    if (boff0 + (uint64_t)cap <= write_off || boff0 >= wend0) {
                        const uint32_t stride0 =
                            ((cap + clu_bytes0 - 1u) / clu_bytes0) * clu_bytes0;   /* cap 圆整到整簇 */
                        uint32_t nmax0 = (uint32_t)((uint64_t)ctx->io_scratch_bytes /
                                                    (2u * (uint64_t)stride0));
                        uint32_t chunk0;
                        uint32_t t0;

                        if (nmax0 > FILE_IO_BATCH_MAX) { nmax0 = FILE_IO_BATCH_MAX; }
                        chunk0 = 1u + ws->ec.rem;
                        if (chunk0 > nmax0) { chunk0 = nmax0; }
                        /* 逐块核验：本批每一块都必须**满块**且**不与写区间相交**（末块可能不满 ⇒ 截断） */
                        for (t0 = 0u; t0 < chunk0; t0++) {
                            uint64_t b20 = ((uint64_t)k + (uint64_t)t0) * (uint64_t)cap;
                            uint64_t rem20 = new_size - b20;
                            uint32_t u20 = (rem20 > (uint64_t)cap) ? cap : (uint32_t)rem20;

                            /* ★ I4：批内遇到洞就截断（同覆盖批写：洞块不占簇，不能并入本笔写） */
                            if (u20 != cap || (b20 + (uint64_t)cap > write_off && b20 < wend0) ||
                                file_block_is_hole(hole_mode, rd, b20, u20, write_off, write_base,
                                                   write_len, old_size) != 0u) {
                                chunk0 = t0;
                                break;
                            }
                        }
                        if (chunk0 >= 2u) {
                            uint8_t *datas0 = ctx->io_scratch;
                            const uint32_t soff0 = chunk0 * stride0;   /* staging 段起点（整簇对齐） */
                            const uint32_t slen0 = ctx->io_scratch_bytes - soff0;
                            uint8_t *staging0 = ctx->io_scratch + soff0;
                            stfs_st_io_result_t mres0;
                            uint32_t read_ok0 = 1u;

                            /* ① 读旧内容进 datas 前段（每块一次整块读；空洞补 0 与 file_block_fill 同语义） */
                            for (t0 = 0u; t0 < chunk0; t0++) {
                                uint64_t b20 = ((uint64_t)k + (uint64_t)t0) * (uint64_t)cap;
                                uint8_t *dst0 = datas0 + (size_t)t0 * (size_t)cap;

                                file_blockhead_put(ws->heads + (size_t)t0 * STFS_META_FILE_BLOCKHEAD_BYTES,
                                                   FILE_BH_V2, 0u, cap,
                                                   ((k + t0 + 1u) == nblocks)
                                                       ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                                if (b20 >= old_size) {
                                    memset(dst0, 0, (size_t)cap);
                                } else {
                                    uint32_t got0 = cap;

                                    if ((uint64_t)got0 > old_size - b20) {
                                        got0 = (uint32_t)(old_size - b20);
                                    }
                                    rc = file_reader_read(rd, b20, got0, dst0);
                                    if (rc != STFS_OK) { read_ok0 = 0u; break; }
                                    if (got0 < cap) {
                                        memset(dst0 + got0, 0, (size_t)(cap - got0));
                                    }
                                }
                            }
                            if (read_ok0 == 0u) {
                                /* 读旧内容失败 ⇒ 与改前同一条出口（一个字节都还没写） */
                                file_extent_log_release_all(&ws->alloc);
                                return rc;
                            }
                            memset(&mres0, 0, sizeof(mres0));
                            mres0.struct_size = (uint32_t)sizeof(mres0);
                            /* ② 一笔写 n 簇（两段不重叠由 stride0 的取整保证，这里再复核一次 staging 长度） */
                            if ((uint32_t)chunk0 * clu_bytes0 <= slen0 &&
                                stfs_st_write_clusters_headed(ctx->storage_handle, cur, chunk0,
                                                              ws->heads,
                                                              (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                              datas0, cap, staging0, slen0,
                                                              (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                                              &mres0) == STFS_OK) {
                                /* ★ I4：A 档合并写一次覆盖 chunk0 块 ⇒ 段表补齐 chunk0-1 个簇 */
                                if (file_chain_seg_log_push(map_log, cur + 1u, chunk0 - 1u) == 0u) {
                                    file_extent_log_release_all(&ws->alloc);
                                    return STFS_ERR_NO_SPACE;
                                }
                                for (t0 = 1u; t0 < chunk0; t0++) {
                                    stfs_cluster_t tmpc = 0u;
                                    if (file_extent_cursor_take(&ws->ec, &tmpc) == 0u) {
                                        file_extent_log_release_all(&ws->alloc);
                                        return STFS_ERR_NO_SPACE;
                                    }
                                }
                                k += chunk0;
                                continue;
                            }
                            /*
                             * ③ 合并写失败 ⇒ **逐块回退**（不能整批放弃）：数据已在 datas 里，逐簇重发
                             *   `[块头][cap]` 这一笔（与改前每块的字节/位置逐字相同）。
                             *   为什么不退回 file_block_fill：旧内容已经读进 datas，而 reader 游标
                             *   **只前进**（`file_reader_avail` 对回退报 CORRUPT）⇒ 重读必红。
                             */
                            for (t0 = 0u; t0 < chunk0; t0++) {
                                stfs_st_io_result_t bres0;

                                memset(&bres0, 0, sizeof(bres0));
                                bres0.struct_size = (uint32_t)sizeof(bres0);
                                rc = stfs_st_cluster_write_headed(
                                    ctx->storage_handle, (stfs_cluster_t)(cur + t0),
                                    ws->heads + (size_t)t0 * STFS_META_FILE_BLOCKHEAD_BYTES,
                                    (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                    datas0 + (size_t)t0 * (size_t)cap, cap,
                                    (uint32_t)STFS_ST_PURPOSE_NORMAL, &bres0);
                                if (rc != STFS_OK) {
                                    file_extent_log_release_all(&ws->alloc);
                                    return rc;
                                }
                            }
                            /* ★ I4：逐块回退也是一次覆盖 chunk0 块 ⇒ 段表补齐 chunk0-1 个簇 */
                            if (file_chain_seg_log_push(map_log, cur + 1u, chunk0 - 1u) == 0u) {
                                file_extent_log_release_all(&ws->alloc);
                                return STFS_ERR_NO_SPACE;
                            }
                            for (t0 = 1u; t0 < chunk0; t0++) {
                                stfs_cluster_t tmpc = 0u;
                                if (file_extent_cursor_take(&ws->ec, &tmpc) == 0u) {
                                    file_extent_log_release_all(&ws->alloc);
                                    return STFS_ERR_NO_SPACE;
                                }
                            }
                            k += chunk0;
                            continue;
                        }
                    }
                }
#endif
                {
                    uint64_t boff = (uint64_t)k * (uint64_t)cap;
                    uint64_t wend = write_off + write_len;

                    if (used != 0u && boff >= write_off && boff + (uint64_t)used <= wend) {
                        stfs_st_io_result_t coco;

                        memset(&coco, 0, sizeof(coco));
                        coco.struct_size = (uint32_t)sizeof(coco);
                        stfs_st_dbg_op = 3;   /* batch */
                        stfs_meta_dbg_fill_fallback_n++;
                        stfs_meta_dbg_fallback_clu = (unsigned long long)cur;
                        rc = stfs_st_cluster_write_headed(
                            ctx->storage_handle, (stfs_cluster_t)cur,
                            bhdr, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                            write_base + (size_t)(boff - write_off), used,
                            (uint32_t)STFS_ST_PURPOSE_NORMAL, &coco);
                    } else {
                        /* 块头与数据区**同一笔写**：改前是「先写头、再分段写数据」，现由
                         * file_block_fill 内部一次写出 [0, HEAD+used)（2026-11-13，Lead 裁定）。 */
                        rc = file_block_fill(ctx, cur, (uint64_t)k * (uint64_t)cap, used,
                                             write_off, write_base, write_len, old_size, bhdr, rd);
                    }
                }
                if (rc != STFS_OK) {
                    file_extent_log_release_all(&ws->alloc);
                    return rc;
                }
                k += 1u;
        }
    }
    /* 空段表（nblocks ≥ 1 时不可能）⇒ 说明记账违约，如实失败；段日志按工作区分块、无固定段数上限。 */
    if (map_log->total == 0u) {
        /* 空段表（nblocks ≥ 1 时不可能）⇒ 说明记账违约，如实失败 */
        file_extent_log_release_all(&ws->alloc);
        return STFS_ERR_NO_SPACE;
    }
    first = map_log->head->segs[0].first;   /* 段表首段（块 0 是洞 ⇒ STFS_CLUSTER_NONE） */
    *out_first = first;
    *out_count = nblocks;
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
    stfs_subject_t *acc;             /* H-37：ctx->dir_scratch（原栈 320 B） */
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint8_t  fbuf[STFS_META_FILEHEAD_BYTES];
    uint32_t got = 0u;
    uint32_t flen;
    const char *name = NULL;
    uint32_t nlen = 0u;
    uint32_t attrs_slots;
    uint32_t image_hash = 0u;
    stfs_status_t rc;

    if (opts == NULL || out_handle == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * ★ S0（task-155，2026-12-14）：**ADS 准入闸门** —— 本版没有流存储，给了流名就必须拒绝，
     *   不许"静默返回默认流"（那是 ❌ 静默禁用：调用方以为在写 `file:alt`，实际写进**文件本体**，
     *   返回值还与没给流名时逐字无差）。
     *
     * 为什么不是"契约允许降级"：`stfs.h:1285-1292` 的主语是「**名字缺省** ⇒ 打开默认流照常成功」
     *   —— 那是加性 ABI 纪律的配套句（老调用方按旧 `struct_size` 自述必须还能用），
     *   **不**给「给了名字就静默给默认流」许可。同一契约在别处明令禁止静默替换
     *   （`meta.h:944-945` / `:991-993`「假属性行为已撤销」）。
     *
     * ⚠ 方向：`struct_size == 0` 或 `< sizeof` ⇒ 尾部**没声明** ⇒ **不读**它、按默认流继续。
     *   这与本文件 `file_extent_query`（`opts->struct_size != 0 && < sizeof` ⇒ 拒）**方向相反**：
     *   那里是调用方声明了尺寸却给不全；这里是老调用方**没声明**新增的尾部 —— 照抄会回归 64 B 调用方。
     *
     * 分类（判定就在动作点，理由在此）：
     *   · 流名非空 = 🟦 客观不允许（本版无流存储）⇒ `NOT_SUPPORTED`；
     *   · 半套参数（有指针无长度 / 有长度无指针）= 调用错误 ⇒ `INVALID_ARG`（不是"不支持"）。
     */
    if (opts->struct_size != 0u && opts->struct_size >= (uint32_t)sizeof(*opts)) {
        if (opts->stream_name != NULL && opts->stream_name_bytes != 0u) {
            return STFS_ERR_NOT_SUPPORTED;
        }
        if ((opts->stream_name == NULL) != (opts->stream_name_bytes == 0u)) {
            return STFS_ERR_INVALID_ARG;
        }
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
    if (opts->struct_size >= (uint32_t)(offsetof(stfs_file_open_options_t, image_hash) +
                                       sizeof(opts->image_hash))) {
        image_hash = opts->image_hash;
    }
    acc = (stfs_subject_t *)(void *)stfs_meta_ctx_i(ctx)->dir_scratch;
    /*
     * ★ **只读挂载必须能读文件**（2026-09-29 修复；修复流 Finding A + 统筹批准）：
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
    /* B1.2 裁定：回收站视图保留名闸门只管新建（CREATE）；打开已存在（含老保留名）
     * 只走历史名字规则（策略去掉 RECYCLE_VIEW 位）⇒ 不会因保留名被拒。 */
    if ((opts->flags & (uint64_t)STFS_FILE_FLAG_CREATE) != 0u) {
        rc = stfs_meta_check_name_at(name, STFS_META_MAX_NAME_BYTES, NULL,
                                     (opts->dir == volume || opts->dir == STFS_HANDLE_INVALID)
                                         ? 1u : 0u, NULL);
    } else {
        stfs_meta_name_policy_t npol;

        memset(&npol, 0, sizeof(npol));
        npol.struct_size = (uint32_t)sizeof(npol);
        npol.flags = (uint32_t)STFS_META_NAME_POLICY_WINDOWS &
                     ~(uint32_t)STFS_META_NAME_POLICY_RECYCLE_VIEW;
        rc = stfs_meta_check_name_at(name, STFS_META_MAX_NAME_BYTES, &npol, 0u, NULL);
    }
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
        slot->image_hash = image_hash;
        slot->reserved_img = 0u;
        stfs_pred_app_on_open(ctx, image_hash, &slot->subject, 0u);
        if (out_attrs != NULL) {
            stfs_file_attrs_t at;
            at.struct_size = STFS_META_ATTR_REC_BYTES;
            attrs_slots = dh.attrs_cap / stfs_meta_attr_stride_for_version(dh.version);
            if ((uint32_t)e.attrs_slot < attrs_slots &&
                stfs_meta_attrs_area_get_any(buf + dh.attrs_off, dh.attrs_cap,
                                             stfs_meta_attr_stride_for_version(dh.version),
                                             e.attrs_slot, &at) == STFS_OK) {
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
    /* 配额：建对象前判卷级 `limit_inodes` 硬限制（动作点 = 对象真的要被创建的这一处）。
     * 无配额时是一次判空；实现只有 quota.c 的一份（`stfs_meta_quota_gate_create`）。 */
    {
        stfs_status_t qrc = stfs_meta_quota_gate_create(volume);

        if (qrc != STFS_OK) {
            return qrc;
        }
    }
    /* --- 创建空文件（父目录条目 + 文件对象，同一事务）----------------------------- */
    {
        stfs_meta_dirent_t ne;
        uint32_t slot_idx = 0u;
        uint32_t fid;
        uint8_t *attrs;
        stfs_file_attrs_t at;
        stfs_subject_t chunk_subj;
        uint32_t new_entry_off = 0u;   /* 新条目在落点块里的偏移（维护索引用） */
        stfs_meta_create_ctx_t cc;
        uint32_t create_special = 0u;
        uint32_t want_v2 = 0u;
        uint32_t cg_saved = 0u, cg_forced = 0u;

        /* 2026-12-21 ②：创建模板/父继承先读（此时 obj_scratch 空闲；父 blob 复制成子 blob） */
        if (opts->struct_size >= (uint32_t)(offsetof(stfs_file_open_options_t, create_special_bits) + sizeof(uint32_t))) {
            create_special = opts->create_special_bits;
        }
        rc = stfs_meta_create_prepare(volume, opts->dir, create_special, NULL, 0u, &cc);
        if (rc != STFS_OK) {
            return rc;
        }
        want_v2 = (cc.profile_set != 0u || cc.parent_sec != 0u || cc.create_special != 0u ||
                   cc.sd_cluster != 0u || cc.xa_cluster != 0u) ? 1u : 0u;

        /* 保证末块还能放一条（满则按需扩一块；扩容规则只在 dir.c::ensure_room 一处），
         * 然后**重新读末块**：扩过块之后末块换了，而且必须拿到**这一块自己的主体**
         * （块 i>0 的主体 ≠ 目录自身主体；拿错了会把块 0 的内容顶掉）。 */
        rc = stfs_meta_dir_ensure_room(volume, &psubj, name);
        if (rc != STFS_OK) {
            stfs_meta_create_discard(ctx, &cc);
            return rc;
        }
        rc = stfs_meta_dir_load_ex(volume, &psubj, buf, &dv, &dh, &got, &chunk_subj);
        if (rc != STFS_OK) {
            stfs_meta_create_discard(ctx, &cc);
            return rc;
        }
        if (dh.version == STFS_META_DIR_VERSION_V2) {
            want_v2 = 1u;
        }
        if (want_v2 != 0u && dh.version == 1u) {
            stfs_meta_dir_head_t nh;

            rc = stfs_meta_dirhead_upgrade_v2(buf, got, buf, got, &nh);
            if (rc != STFS_OK) {
                stfs_meta_create_discard(ctx, &cc);
                return rc;
            }
            dh = nh;
            rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(buf), dh.entry_bytes, dh.entry_cap);
            if (rc != STFS_OK) {
                stfs_meta_create_discard(ctx, &cc);
                return rc;
            }
        } else if (dh.version != STFS_META_DIR_VERSION_V2 && dh.version != 1u) {
            stfs_meta_create_discard(ctx, &cc);
            return STFS_ERR_CORRUPT;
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
                stfs_meta_create_discard(ctx, &cc);
                return rc;
            }
            fid = oid;
        }
        ne.subject.a = fid;
        ne.subject.b = 0u;
        ne.name_hash = stfs_meta_name_hash(name);
        ne.name = name;
        rc = stfs_meta_attrs_area_alloc_any(attrs, dh.attrs_cap, stfs_meta_attr_stride_for_version(dh.version), &slot_idx);
        if (rc != STFS_OK) {
            stfs_meta_create_discard(ctx, &cc);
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
        if (want_v2 != 0u) {
            rc = stfs_meta_create_attr_write(ctx, &cc, 0u, attrs, dh.attrs_cap,
                                             stfs_meta_attr_stride_for_version(dh.version), slot_idx, &at);
        } else {
            rc = stfs_meta_attrs_area_put_v1_any(attrs, dh.attrs_cap, stfs_meta_attr_stride_for_version(dh.version), slot_idx, &at);
        }
        if (rc != STFS_OK) {
            stfs_meta_create_discard(ctx, &cc);
            return rc;
        }
        ne.attrs_slot = slot_idx;
        rc = stfs_meta_dirview_insert(&dv, &ne);
        if (rc != STFS_OK) {
            stfs_meta_create_discard(ctx, &cc);
            return rc;
        }
        stfs_meta_dirhead_set_entry_bytes(buf, dv.used);
        {
            /* 新条目的块内偏移：内存视图里查一次（零 I/O），维护索引时要用它。 */
            uint32_t ins_off = 0u;

            if (stfs_meta_dirview_find(&dv, name, NULL, &ins_off) != STFS_OK) {
                ins_off = 0xFFFFFFFFu;   /* 查不到 ⇒ 维护时按"超界"处理（作废索引） */
            }
            new_entry_off = ins_off;
        }
        (void)new_entry_off;   /* 变异构建里维护被 ifndef 关掉时压住 unused */
        slot = stfs_meta_slot_alloc(volume, STFS_META_SLOT_FILE, &ne.subject, 0u);
        if (slot == NULL) {
            stfs_meta_create_discard(ctx, &cc);
            return STFS_ERR_NO_SPACE;
        }
        slot->parent = psubj;
        slot->attrs_slot = ne.attrs_slot;
        slot->has_parent = 1u;
        slot->image_hash = image_hash;
        slot->reserved_img = 0u;
        flen = stfs_meta_filehead_init(fbuf, (uint32_t)sizeof(fbuf));
        if (flen == 0u) {
            stfs_meta_slot_free(slot);
            stfs_meta_create_discard(ctx, &cc);
            return STFS_ERR_NO_SPACE;
        }
        /* H-33②：本次提交成功后要按继承 blob 数登记 UNDO_NEW_BLOB ⇒ 先做容量预检（够则零开销）。 */
        rc = file_cg_precommit(ctx, ((cc.sd_cluster != 0u) ? 1u : 0u) +
                                    ((cc.xa_cluster != 0u) ? 1u : 0u),
                               &cg_saved, &cg_forced);
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
        }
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
        file_cg_precommit_end(ctx, cg_saved, cg_forced);
        if (rc != STFS_OK) {
            if (txn != 0u) { (void)stfs_meta_txn_abort(volume, txn); }
            stfs_meta_slot_free(slot);
            stfs_meta_create_discard(ctx, &cc);
            return rc;
        }
        stfs_meta_create_cg_undo_blobs(ctx, &cc);   /* H-33②：pending 组内创建回滚归还继承 blob */
        /* ★2026-12-03：条目写提交后**结转**链长（插入条目不改变链长）⇒ 后续链路调用不必重走整链。 */
        stfs_meta_dir_chain_cache_carry(ctx, &psubj);
        /* ★2026-12-03：父目录多了 1 条文件条目 ⇒ 父目录的目录名索引作废（**提交成功之后**，
         *   清单 A 的"file.c 的文件创建"）。少了这一钩子，紧接着的按名查找会查不到刚建的文件。
         *   MUT_FILE_CREATE（仅测试构建）：跳过 ⇒ 建文件后立刻 find 必须红。 */
#ifndef STFS_DIR_IDX_MUT_FILE_CREATE
        /* 维护而不是作废：追加"重建后必然得到的那一行"⇒ 表继续有效。 */
        stfs_meta_dir_index_note_insert(ctx, &psubj, stfs_meta_name_fold_hash_n(ne.name, (uint32_t)ne.name_len),
                              ne.subject.a, (uint32_t)chunk_subj.b, new_entry_off, ne.attrs_slot);
#endif
        stfs_pred_app_on_open(ctx, image_hash, &slot->subject, 1u);
        if (out_attrs != NULL) {
            *out_attrs = at;
        }
        *out_handle = (stfs_handle_t)(uintptr_t)slot;
        if (out_created != NULL) {
            *out_created = 1u;
        }
        /* I7：变更流（文件创建提交成功；目录创建挂在 dir.c 的 dir_create）。 */
        stfs_meta_usn_note(ctx, STFS_META_USN_REASON_FILE_CREATE, (uint64_t)ne.subject.a,
                           (uint64_t)psubj.a, name, nlen);
        /* ★oldtix2 残①：新增文件 ⇒ 父目录 modified_ns 前进（子项事务已提交） */
        (void)stfs_meta_dir_touch_parent_mtime(volume, opts->dir, 0);
        return STFS_OK;
    }
}


/* ==========================================================================
 * ★ B 类 #extent_query（Lead 2026-11-12 批准）：文件偏移 → 段的**唯一**观察面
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
 *   · ★2026-12-21（流式游标）：段表链段数**无固定上限**（只受盘空间）；链结构损坏 ⇒ 原错误码上浮，
 *     且 `entry_count = 0`（**不假装走完**，也不给半份）；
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
    /* ★2026-12-21（流式）：段表不占栈、也不整链入内存 —— 工作区里只放一个分片游标（~1.6 KiB），
     *   逐段吐给调用方。段数不再有 256 的墙。工作区不够 ⇒ 如实 NO_SPACE（绝不退回栈上大数组）。 */
    file_map_verify_work_t *vw;
    uint32_t vmark;
    stfs_file_extent_t *ents;
    uint32_t got = 0u;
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
    /* H-07：参数/句柄校验先于 retire guard（无效调用不产生 retire 副作用）。 */
    slot = stfs_meta_slot_of(opts->file, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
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
    rc = stfs_meta_subject_read_core(volume, &slot->subject, hbuf, (uint32_t)sizeof(hbuf), &got, &gen);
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
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
        /* ★task-236a：map3 的压缩页段语义（每逻辑页一段；1..K 簇、byte_length=逻辑页长）
         *   见 file_cm_extent_query()。 */
        return file_cm_extent_query(ctx, &fh, size, cs, opts, out);
    }
    if (fh.map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK) {
        STFS_RET_CORRUPT();
    }
    vmark = stfs_meta_ctx_i(ctx)->work_used;
    vw = (file_map_verify_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*vw));
    if (vw == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    file_map_stream_init(&vw->st, ctx, fh.map_blk, (uint64_t)fh.block_count);
    ents = (stfs_file_extent_t *)opts->entries;
    for (;;) {
        stfs_cluster_t rf = 0u;
        uint32_t rl = 0u;
        uint32_t has = 0u;
        uint64_t run_off = off;
        uint64_t run_bytes;

        rc = file_map_stream_next(&vw->st, &rf, &rl, &has);
        if (rc != STFS_OK) {
            /* 不给半份：失败时清掉已写计数（BUFFER_TOO_SMALL 保留旧语义） */
            out->entry_count = 0u;
            out->next_offset = (rc == STFS_ERR_BUFFER_TOO_SMALL) ? opts->start_offset : 0u;
            stfs_meta_ctx_i(ctx)->work_used = vmark;
            return rc;
        }
        if (has == 0u) { break; }
        run_bytes = (uint64_t)rl * cs;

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
        if (rf == STFS_CLUSTER_NONE) {
            ents[emitted].flags = (uint32_t)STFS_EXTENT_HOLE;
            ents[emitted].first_cluster = 0u;
            ents[emitted].cluster_count = 0u; /* 洞不占簇 */
        } else {
            ents[emitted].flags = (uint32_t)STFS_EXTENT_DATA;
            ents[emitted].first_cluster = rf;
            ents[emitted].cluster_count = (uint64_t)rl;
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
    stfs_meta_ctx_i(ctx)->work_used = vmark;                    /* 所有出口都必须复位（漏一处 = 工作区泄漏） */
    return STFS_OK;
}

/* ==========================================================================
 * ★ R9（Lead 2026-11-13 裁定）：`file_query` 的 40 侧唯一入口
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
 * **回收站里的对象（Lead 裁定 D，2026-11-13）：下面两件事同时成立，这是设计不是缺陷**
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
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    /* ① 门控：先于一切查找（旧卷 = 这个卷查不了，不是「没有这个文件」）
     *
     * REV:2026-12-02-3 **这一档已经整个退役**：`format_minor < REVERSE_PTR` 的卷现在在
     * `stfs_meta_volume_open` 里就**如实拒**（`NOT_SUPPORTED`，人类当天裁定「V1 兼容允许撤」）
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
    for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
        const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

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

        for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
            const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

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
    rc = stfs_meta_attrs_area_get_any(ctx->obj_scratch + dh.attrs_off, dh.attrs_cap,
                                        stfs_meta_attr_stride_for_version(dh.version), aslot, out_attrs);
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
     * ★ B2（小文件合并）· 步骤 3c：**关闭时自动收纳**（人类裁定 Q5；零持久游标）。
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
        (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_IDLE ||
         stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_COMMITTED)) {
        /* ★2026-12-31（D2-(b)/task-33）：写后批量收纳触发面（默认关）。
         *   every==0 ⇒ 原逐次关闭收纳（逐字不变）；every>0 ⇒ 关闭时不收，只累计合格关闭数，
         *   满 every 次后调一次 stfs_meta_pack_absorb_batch（全卷一次），随后 pending 归零。
         *   只在同一组合格条件（有 scratch/可写/非事务中/有父）下计数与触发；
         *   失败如实上浮（不改关闭语义：数据已提交，句柄照样释放）。 */
        if (stfs_meta_ctx_i(ctx)->pack_batch_every != 0u) {
            if (stfs_meta_ctx_i(ctx)->pack_batch_pending != 0xFFFFFFFFu) {
                stfs_meta_ctx_i(ctx)->pack_batch_pending += 1u;
            }
            if (stfs_meta_ctx_i(ctx)->pack_batch_pending >= stfs_meta_ctx_i(ctx)->pack_batch_every) {
                stfs_status_t brc = stfs_meta_pack_absorb_batch(slot->volume, ctx->pack_scratch,
                                                                ctx->pack_scratch_bytes, 0u, &absorbed);
                stfs_meta_ctx_i(ctx)->pack_batch_pending = 0u;
                stfs_meta_ctx_i(ctx)->pack_batch_runs += 1u;
                stfs_meta_ctx_i(ctx)->pack_batch_members += absorbed;
                rc = brc;
            }
        } else {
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
             * ★ 2026-11-13 回退说明（Lead 裁定 2）：这里曾有一版「先快照再逐个收」的加固，**已回退**。
             *   它消除的隐患（遍历期间持主体表内指针、而 absorb 会改写表）是真的，但**不是 P1 根因**
             *   —— 真根因是「枚举把**目录块主体**当成目录」（见 `dir.c::dir_row_is_directory`）。
             *   按约定：**没有能红的判据的改动不进核心路径**。将来若要让它回来，须带一条能红的判据单独一批。
             */
            for (di = 0u; di < stfs_meta_ctx_i(ctx)->subject_table.head.count; di++) {
                const stfs_meta_subject_entry_t *drow = &stfs_meta_ctx_i(ctx)->subject_table.entries[di];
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
    }
    /* ★ v1.31.1（任务 158）：**关句柄 ⇒ 该句柄持有的锁全部释放**（契约 §⑤ ①）。
     * 为什么必须在 `stfs_meta_slot_free` **之前**：锁的归属键里有句柄身份，而身份由槽下标派生；
     *   槽一旦释放、下标可能被别人复用，那个身份就再也对不上了（旧锁会活到卸载）。
     * 为什么按句柄而不是按 owner：同 owner 的**另一个**句柄的锁不该因这次关闭消失（Windows/POSIX 同口径）。
     * 释放条数不回传给调用方：关闭语义不受影响（数据已提交，句柄照样释放），但它可被测试数出来。 */
    if (ctx != NULL) {
        (void)stfs_meta_lock_release_slot(ctx, slot);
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
    return stfs_meta_attrs_area_get_any(buf + dh->attrs_off, dh->attrs_cap,
                                      stfs_meta_attr_stride_for_version(dh->version),
                                      slot->attrs_slot, out);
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
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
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
#if STFS_META_CAP_GATE
    /*
     * ★能力闸门（2026-12-14，I3 语义缺陷修复）：属性面是**能力位的写入口**。
     *   位 2 `STFS_CAP_COMPRESSION` / 位 3 `STFS_CAP_ENCRYPTION` 本实现**不宣称**
     *   （零引擎，逐位表见 `verify/capability-bits.md`），可旧行为一直允许调用方把
     *   `ATTR_PATCH_COMPRESSION = 1` 写进属性槽 ⇒ 读回一个「数据已压缩」的**假属性**
     *   （字节一个都没压）。这比「如实不支持」坏一档：调用方据此以为压缩生效了。
     *   现在：请求的补丁位要求一个没被宣称的能力位 ⇒ `STFS_ERR_NOT_SUPPORTED`
     *   （与上面 `SIZE_BYTES` 同口径：请求本身**合法**，缺的是实现能力 ⇒ 不用
     *   `INVALID_ARG`；假属性是骗人，笼统参数错会让人以为是调用方写错了）。
     *   位置：放在**句柄校验之前** —— 能力是**实现属性**，与哪个卷、哪个句柄无关；
     *   这样假属性在任何路径上都写不进去（坏句柄也先被这条拒，与 SIZE_BYTES 一致）。
     */
    if (stfs_meta_attr_patch_requires_caps(patch->mask) != 0u) {
        uint64_t caps = 0u;

        if (stfs_meta_impl_caps(&caps) != STFS_OK ||
            stfs_meta_attr_patch_missing_caps(patch->mask, caps) != 0u) {
            return STFS_ERR_NOT_SUPPORTED;
        }
    }
#endif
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
    rc = stfs_meta_attrs_area_put_v1_any(buf + dh.attrs_off, dh.attrs_cap,
                                      stfs_meta_attr_stride_for_version(dh.version),
                                      slot->attrs_slot, &at);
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
    /* I7：变更流（属性改动提交成功）。 */
    stfs_meta_usn_note(ctx, STFS_META_USN_REASON_BASIC_INFO_CHANGE,
                       (uint64_t)slot->subject.a,
                       (slot->has_parent != 0u) ? (uint64_t)slot->parent.a : 0u, NULL, 0u);
    if (affected != NULL && affected_count != NULL) {
        affected[0] = slot->parent;
        *affected_count = 1u;
    } else if (affected_count != NULL) {
        *affected_count = 1u;
    }
    return STFS_OK;
}

/* 2026-12-21：目录句柄在重启后重新打开时 `StfsWinDirOpen` 只 alloc 槽、没有
 * parent/attrs_slot；旧路径直接 NOT_SUPPORTED ⇒ attrib -h -s 失败、属性显示仍靠
 * FCB 缓存。反向指针（R9）是权威：按本句柄主体在主体表行取
 * parent_folder_id/attrs_slot，再按父目录 FolderId 找带盐的父主体。 */
static stfs_status_t file_attr_v2_locate(stfs_meta_context_t *ctx,
                                         stfs_meta_handle_slot_t *slot,
                                         stfs_subject_t *out_parent,
                                         uint32_t *out_attrs_slot)
{
    uint32_t i;
    uint32_t pid = 0u, aslot = 0u, found = 0u;
    stfs_subject_t psubj;

    if (slot->has_parent != 0u) {
        *out_parent = slot->parent;
        *out_attrs_slot = slot->attrs_slot;
        return STFS_OK;
    }
    if (ctx->ledger.format_minor >= (uint32_t)STFS_DISK_FORMAT_MINOR_REVERSE_PTR) {
        for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
            const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

            if (row->state == (uint32_t)STFS_SUBJECT_STATE_DEAD ||
                row->subject.kind != slot->subject.kind ||
                row->subject.a != slot->subject.a ||
                row->subject.b != slot->subject.b) {
                continue;
            }
            pid = row->parent_folder_id;
            aslot = row->attrs_slot;
            found = 1u;
            break;
        }
        if (found != 0u) {
            psubj.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
            psubj.a = pid;
            psubj.b = 0u;
            if (pid != 0u) {
                uint32_t have = 0u;

                for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
                    const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

                    if (row->subject.kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG ||
                        row->subject.a != pid || row->state == (uint32_t)STFS_SUBJECT_STATE_DEAD) {
                        continue;
                    }
                    psubj = row->subject;        /* 带 b（盐） */
                    have = 1u;
                    break;
                }
                if (have == 0u) {
                    found = 0u;              /* 父目录主体不在表里 ⇒ 当"无可用反向指针"走扫描 */
                }
            }
            if (found != 0u) {
                /* 2026-12-21（旧行/半升级行回退）：反向指针可能是零值（旧行字段未回填）——
                 *   零值会被误读成"根目录 + 槽 0"。用"能否定位到 (subject, 槽) 的条目"
                 *   校验一次；失败就落到下面的父块扫描（不是直接报错）。
                 *   校验通过后把结果缓存进句柄槽（后续同一句柄不再重复校验/查表）。 */
                stfs_meta_dir_head_t vdh;
                stfs_subject_t vcs;
                uint32_t vci = 0u, vgot = 0u;

                if (stfs_meta_dir_find_chunk_loaded(slot->volume, &psubj, &slot->subject, aslot,
                                                    &vci, ctx->obj_scratch, &vdh, &vcs,
                                                    &vgot) == STFS_OK) {
                    slot->parent = psubj;
                    slot->attrs_slot = aslot;
                    slot->has_parent = 1u;
                    *out_parent = psubj;
                    *out_attrs_slot = aslot;
                    return STFS_OK;
                }
            }
        }
        /* 行不在表里/无反向指针 ⇒ 不直接放弃：落到下面的父块扫描回退。 */
    }
    /* 2026-12-21（旧卷/无反向指针回退）：按目录块扫描定位父条目与属性槽（只读遍历）。
     * 找到后**缓存进句柄槽**（has_parent=1）：同一句柄后续读写不再付扫描代价。
     * 限制：只修内存槽，不回写主体表行（盘上格式与旧行保持原样）。 */
    {
        stfs_status_t src = dir_find_subject_any_core(slot->volume, &slot->subject,
                                                      &psubj, &aslot);

        if (src != STFS_OK) {
            return (src == STFS_ERR_NOT_FOUND) ? STFS_ERR_NOT_SUPPORTED : src;
        }
        slot->parent = psubj;
        slot->attrs_slot = aslot;
        slot->has_parent = 1u;
        *out_parent = psubj;
        *out_attrs_slot = aslot;
        return STFS_OK;
    }
}

/* 2026-12-21：属性 v2 读内部实现体（无 guard；create_prepare 写路径也用）。 */
stfs_status_t stfs_meta_attr_v2_get_core(stfs_handle_t volume, stfs_handle_t handle,
                                         stfs_meta_attr_v2_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dir_head_t dh;
    stfs_subject_t cs;
    stfs_subject_t psubj;
    uint32_t aslot = 0u;
    uint8_t *buf;
    uint32_t ci = 0u, got = 0u;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (handle == volume) {
        return stfs_meta_root_attr_get_core(volume, out);   /* ★oldtix3 残③④：卷根（无句柄槽） */
    }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL ||
        (slot->kind != STFS_META_SLOT_FILE && slot->kind != STFS_META_SLOT_DIR)) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = file_attr_v2_locate(ctx, slot, &psubj, &aslot);
    if (rc != STFS_OK) { return rc; }
    buf = ctx->obj_scratch;
    rc = stfs_meta_dir_find_chunk_loaded(volume, &psubj, &slot->subject,
                                        aslot, &ci, buf, &dh, &cs, &got);
    if (rc != STFS_OK) { return rc; }
    rc = stfs_meta_attrs_area_get_v2(buf + dh.attrs_off, dh.attrs_cap,
                                     stfs_meta_attr_stride_for_version(dh.version),
                                     aslot, NULL, out);
    if (rc != STFS_OK) { return rc; }
    (void)cs;
    return STFS_OK;
}

/* 公共读入口（W1B/P1）：有挂起提交组时先 retire 再服务读。 */
stfs_status_t stfs_meta_attr_v2_get(stfs_handle_t volume, stfs_handle_t handle,
                                    stfs_meta_attr_v2_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_status_t rrc;

    if (ctx == NULL || ctx->obj_scratch == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rrc = stfs_meta_read_retire_ctx(ctx);
    if (rrc != STFS_OK) { return rrc; }
    return stfs_meta_attr_v2_get_core(volume, handle, out);
}

/* 2026-12-21：属性 v2 写（整条替换；父目录块 v1 时先惰性升级 v2，同事务提交）。 */
stfs_status_t stfs_meta_attr_v2_set(stfs_handle_t volume, stfs_handle_t handle,
                                    const stfs_meta_attr_v2_t *attr,
                                    stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dir_head_t dh, nh;
    stfs_subject_t cs;
    stfs_subject_t psubj;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint32_t ci = 0u, got = 0u, stride, aslot = 0u;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL || attr == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_attr_v2_validate(attr);
    if (rc != STFS_OK) { return rc; }
    if (handle == volume) {
        /* ★oldtix3 残③④：卷根属性写（根块 0 属性槽 + flags，同一事务） */
        rc = stfs_meta_root_attr_set(volume, attr);
        if (rc == STFS_OK) {
            memset(&psubj, 0, sizeof(psubj));
            psubj.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
            if (affected != NULL && affected_count != NULL) {
                affected[0] = psubj;
                *affected_count = 1u;
            } else if (affected_count != NULL) {
                *affected_count = 1u;
            }
        }
        return rc;
    }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL ||
        (slot->kind != STFS_META_SLOT_FILE && slot->kind != STFS_META_SLOT_DIR)) {
        return STFS_ERR_INVALID_HANDLE;
    }
    {
        rc = file_attr_v2_locate(ctx, slot, &psubj, &aslot);
        if (rc != STFS_OK) { return rc; }
    }
    /* 身份/类别不可由属性写改掉（防止把记录写成别的对象/错类别） */
    if (attr->v1.struct_size != STFS_META_ATTR_REC_BYTES ||
        attr->v1.subject.kind != slot->subject.kind ||
        attr->v1.subject.a != slot->subject.a ||
        attr->v1.subject.b != slot->subject.b) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((slot->kind == STFS_META_SLOT_DIR) != (attr->v1.class_ == STFS_META_ATTR_CLASS_DIR)) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) { return rc; }
    buf = ctx->obj_scratch;
    rc = stfs_meta_dir_find_chunk_loaded(volume, &psubj, &slot->subject,
                                        aslot, &ci, buf, &dh, &cs, &got);
    if (rc != STFS_OK) { return rc; }
    if (dh.version == 1u) {
        rc = stfs_meta_dirhead_upgrade_v2(buf, got, buf, got, &nh);
        if (rc != STFS_OK) { return rc; }
        dh = nh;
    } else if (dh.version != STFS_META_DIR_VERSION_V2) {
        return STFS_ERR_CORRUPT;
    }
    stride = stfs_meta_attr_stride_for_version(dh.version);
    if (stride != STFS_META_ATTR_REC_V2_BYTES) { return STFS_ERR_CORRUPT; }
    rc = stfs_meta_attrs_area_put_v2(buf + dh.attrs_off, dh.attrs_cap, stride,
                                     aslot, attr);
    if (rc != STFS_OK) { return rc; }
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &cs, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)psubj.a, 0u, 0u, buf, got);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        return rc;
    }
    stfs_meta_usn_note(ctx, STFS_META_USN_REASON_BASIC_INFO_CHANGE,
                       (uint64_t)slot->subject.a,
                       (uint64_t)psubj.a, NULL, 0u);
    if (affected != NULL && affected_count != NULL) {
        affected[0] = psubj;
        *affected_count = 1u;
    } else if (affected_count != NULL) {
        *affected_count = 1u;
    }
    return STFS_OK;
}

/* 2026-12-21（属性并集 v2 · B 段）：blob 引用回收（唯一实现）。
 *   · 批开着 / 有快照 ⇒ 不提前放簇（只记 orphan_clusters：可见的冻结核，绝不误放）；
 *   · 否则经 stfs_meta_object_free 归还（并告知设备 TRIM，同既有对象回收路径）。 */
stfs_status_t stfs_meta_attr_blob_release_ref(stfs_meta_context_t *ctx,
                                              stfs_cluster_t cluster, uint32_t bytes)
{
    uint32_t clusters;

    if (ctx == NULL) { return STFS_ERR_INVALID_ARG; }
    if (cluster == 0u || bytes == 0u) { return STFS_OK; }
    if (bytes > STFS_META_ATTR_BLOB_MAX_BYTES) { return STFS_ERR_CORRUPT; }
    clusters = stfs_meta_object_clusters_for(bytes, ctx->payload_bytes);
    if (clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        return STFS_ERR_CORRUPT;
    }
    if (stfs_meta_batch_of(ctx) != NULL || stfs_meta_has_snapshots(ctx) != 0u) {
        stfs_meta_ctx_i(ctx)->stats.orphan_clusters += clusters;
        g_stfs_dbg_orphan_file_other += clusters;
        return STFS_OK;
    }
    if (file_cg_defer(ctx, STFS_META_CG_REL_ATTR_BLOB, (uint64_t)cluster, (uint64_t)bytes, 0u, 0u) != 0) {
        return STFS_OK;   /* H-27：pending 组内旧 blob 延到组关闭 D 之后再退休 */
    }
    return stfs_meta_object_free(ctx, cluster, clusters);
}

/* 2026-12-21 ②：blob 对象写一次（组头/载荷 + 分配簇 + 落盘；失败即还簇）。 */
static stfs_status_t file_blob_object_write(stfs_meta_context_t *ctx, const uint8_t *data,
                                            uint32_t len, uint64_t id, uint32_t owner_a,
                                            stfs_cluster_t *out_cluster, uint32_t *out_clusters)
{
    uint32_t wmark = stfs_meta_ctx_i(ctx)->work_used;
    uint32_t clusters, total;
    stfs_meta_object_desc_t desc;
    stfs_cluster_t clu = 0u;
    uint8_t *wbuf;
    stfs_status_t rc;

    clusters = stfs_meta_object_clusters_for(len, ctx->payload_bytes);
    if (clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) { return STFS_ERR_NO_SPACE; }
    total = clusters * ctx->payload_bytes;
    if (total / clusters != ctx->payload_bytes) { return STFS_ERR_NO_SPACE; }
    wbuf = (uint8_t *)stfs_meta_work_acquire(ctx, total);
    if (wbuf == NULL) { return STFS_ERR_NO_SPACE; }
    memset(&desc, 0, sizeof(desc));
    desc.kind = (uint32_t)STFS_META_OBJ_ATTR_BLOB;
    desc.id = id;
    desc.gen = 1u;
    desc.epoch = ctx->ledger.epoch + 1u;
    desc.owner_a = owner_a;
    rc = stfs_meta_object_build(&desc, data, len, wbuf, total, ctx->payload_bytes, &clusters);
    if (rc == STFS_OK) {
        rc = stfs_meta_alloc_clusters(ctx, clusters, (uint32_t)STFS_ST_PURPOSE_NORMAL, &clu);
    }
    if (rc == STFS_OK) { rc = stfs_meta_object_write_prepared(ctx, clu, clusters, wbuf); }
    stfs_meta_ctx_i(ctx)->work_used = wmark;
    if (rc != STFS_OK) {
        if (clu != 0u) { (void)stfs_meta_object_free(ctx, clu, clusters); }
        return rc;
    }
    *out_cluster = clu;
    if (out_clusters != NULL) { *out_clusters = clusters; }
    return STFS_OK;
}

/* 2026-12-21 ②：每卷 create profile（内存态）。flags=0 清除（回默认 0022/0/0/0）。 */
stfs_status_t stfs_meta_create_profile_set(stfs_handle_t volume, const stfs_meta_create_profile_t *p)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_ctx_internal_t *ci;

    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (p == NULL || p->struct_size != (uint32_t)sizeof(*p)) { return STFS_ERR_INVALID_ARG; }
    if ((p->umask & ~0777u) != 0u || (p->special_bits & ~STFS_META_ATTR_SPECIAL_MASK) != 0u ||
        (p->flags & ~STFS_META_CREATE_PROFILE_SET) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    ci = stfs_meta_ctx_i(ctx);
    if ((p->flags & STFS_META_CREATE_PROFILE_SET) == 0u) {
        ci->create_umask = STFS_META_CREATE_UMASK_DEFAULT;
        ci->create_uid = 0u;
        ci->create_gid = 0u;
        ci->create_special = 0u;
        ci->create_set = 0u;
        return STFS_OK;
    }
    ci->create_umask = p->umask;
    ci->create_uid = p->uid;
    ci->create_gid = p->gid;
    ci->create_special = p->special_bits;
    ci->create_set = 1u;
    return STFS_OK;
}

stfs_status_t stfs_meta_create_profile_get(stfs_handle_t volume, stfs_meta_create_profile_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    const stfs_meta_ctx_internal_t *ci;

    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (out == NULL) { return STFS_ERR_INVALID_ARG; }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    ci = stfs_meta_ctx_i(ctx);
    if (ci->create_set == 0u) {
        out->umask = STFS_META_CREATE_UMASK_DEFAULT;   /* 默认：文件 0644 / 目录 0755 / uid gid 0 */
        return STFS_OK;
    }
    out->umask = ci->create_umask;
    out->uid = ci->create_uid;
    out->gid = ci->create_gid;
    out->special_bits = ci->create_special;
    out->flags = STFS_META_CREATE_PROFILE_SET;
    return STFS_OK;
}

void stfs_meta_create_discard(stfs_meta_context_t *ctx, stfs_meta_create_ctx_t *c)
{
    if (ctx == NULL || c == NULL) { return; }
    if (c->sd_cluster != 0u) {
        (void)stfs_meta_object_free(ctx, c->sd_cluster,
                                    stfs_meta_object_clusters_for(c->sd_bytes, ctx->payload_bytes));
        c->sd_cluster = 0u;
    }
    if (c->xa_cluster != 0u) {
        (void)stfs_meta_object_free(ctx, c->xa_cluster,
                                    stfs_meta_object_clusters_for(c->xa_bytes, ctx->payload_bytes));
        c->xa_cluster = 0u;
    }
}

/* H-33②：create 提交成功且该提交被 defer 进 pending 组时，新继承的 SD/XATTR blob 不在事务对象/组项里，
 * 组回滚不会归还它们 ⇒ 登记 UNDO_NEW_BLOB（回滚成功路径执行回收，成功关闭丢弃）。 */
void stfs_meta_create_cg_undo_blobs(stfs_meta_context_t *ctx, const stfs_meta_create_ctx_t *c)
{
    uint32_t n;

    if (ctx == NULL || c == NULL || stfs_meta_cg_pending(ctx) == 0u) { return; }
    if (c->sd_cluster != 0u) {
        n = stfs_meta_object_clusters_for(c->sd_bytes, ctx->payload_bytes);
        if (n != 0u) {
            (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_BLOB,
                                        (uint64_t)c->sd_cluster, (uint64_t)n, 0u, 0u);
        }
    }
    if (c->xa_cluster != 0u) {
        n = stfs_meta_object_clusters_for(c->xa_bytes, ctx->payload_bytes);
        if (n != 0u) {
            (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_BLOB,
                                        (uint64_t)c->xa_cluster, (uint64_t)n, 0u, 0u);
        }
    }
}

/* 2026-12-21 ②：创建前读 profile/父 v2 记录，按 INHERIT_SD/XATTR 把父 blob 复制成子 blob
 *  （新簇，不复用父簇）。keep_block 非空时先存一份并在内部 obj_scratch 读操作之后恢复，
 *  供调用方（其父块缓冲区就在 obj_scratch 里）继续写新记录。 */
stfs_status_t stfs_meta_create_prepare(stfs_handle_t volume, stfs_handle_t parent,
                                       uint32_t create_special_bits,
                                       uint8_t *keep_block, uint32_t keep_len,
                                       stfs_meta_create_ctx_t *c)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_attr_v2_t pv2;
    uint32_t p_sd = 0u, p_xa = 0u, len = 0u;
    uint32_t wmark = 0u, rmark = 0u;
    uint8_t *save = NULL, *tmp = NULL;
    stfs_status_t rc = STFS_OK;

    if (ctx == NULL || ctx->obj_scratch == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (c == NULL) { return STFS_ERR_INVALID_ARG; }
    if (create_special_bits != 0u && (create_special_bits & ~STFS_META_ATTR_SPECIAL_MASK) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(c, 0, sizeof(*c));
    ci = stfs_meta_ctx_i(ctx);
    c->umask = STFS_META_CREATE_UMASK_DEFAULT;
    c->create_special = create_special_bits;
    if (ci->create_set != 0u) {
        c->profile_set = 1u;
        c->umask = ci->create_umask;
        c->uid = ci->create_uid;
        c->gid = ci->create_gid;
        c->special = ci->create_special;
    }
    if (parent == STFS_HANDLE_INVALID || parent == volume) { return STFS_OK; }
    if (keep_block != NULL) {
        if (keep_len == 0u || keep_len > STFS_META_DIR_CAP_BYTES) { return STFS_ERR_INVALID_ARG; }
        wmark = ci->work_used;
        save = (uint8_t *)stfs_meta_work_acquire(ctx, keep_len);
        if (save == NULL) { return STFS_ERR_NO_SPACE; }
        memcpy(save, keep_block, keep_len);
    }
    memset(&pv2, 0, sizeof(pv2));
    rc = stfs_meta_attr_v2_get_core(volume, parent, &pv2);
    if (rc != STFS_OK) {
        if (rc == STFS_ERR_NOT_SUPPORTED || rc == STFS_ERR_NOT_FOUND ||
            rc == STFS_ERR_INVALID_HANDLE) {
            rc = STFS_OK;                     /* 父无 v2 记录（根/旧行）：无继承 */
        }
    } else {
        c->parent_sec = pv2.sec_flags & STFS_META_ATTR_SEC_MASK;
        p_sd = ((pv2.sec_flags & STFS_META_ATTR_SEC_INHERIT_SD) != 0u &&
                pv2.sd_cluster != 0u) ? 1u : 0u;
        p_xa = ((pv2.sec_flags & STFS_META_ATTR_SEC_INHERIT_XATTR) != 0u &&
                pv2.xattr_cluster != 0u) ? 1u : 0u;
    }
    if (rc == STFS_OK && (p_sd != 0u || p_xa != 0u)) {
        rmark = ci->work_used;
        tmp = (uint8_t *)stfs_meta_work_acquire(ctx, STFS_META_ATTR_BLOB_MAX_BYTES);
        if (tmp == NULL) {
            rc = STFS_ERR_NO_SPACE;
        }
        if (rc == STFS_OK && p_sd != 0u) {
            rc = stfs_meta_attr_blob_get_core(volume, parent, STFS_META_ATTR_BLOB_SD, tmp,
                                         STFS_META_ATTR_BLOB_MAX_BYTES, &len);
            if (rc == STFS_OK) {
                rc = file_blob_object_write(ctx, tmp, len, (uint64_t)parent, 0u,
                                            &c->sd_cluster, NULL);
            }
            if (rc == STFS_OK) {
                c->sd_bytes = len;
                c->sd_crc = stfs_sp_crc32c(tmp, len);
            }
        }
        if (rc == STFS_OK && p_xa != 0u) {
            rc = stfs_meta_attr_blob_get_core(volume, parent, STFS_META_ATTR_BLOB_XATTR, tmp,
                                         STFS_META_ATTR_BLOB_MAX_BYTES, &len);
            if (rc == STFS_OK) {
                rc = file_blob_object_write(ctx, tmp, len, (uint64_t)parent, 0u,
                                            &c->xa_cluster, NULL);
            }
            if (rc == STFS_OK) {
                c->xa_bytes = len;
                c->xa_crc = stfs_sp_crc32c(tmp, len);
            }
        }
        ci->work_used = rmark;
    }
    if (save != NULL) {
        if (rc == STFS_OK) { memcpy(keep_block, save, keep_len); }
        ci->work_used = wmark;
    }
    if (rc != STFS_OK) { stfs_meta_create_discard(ctx, c); }
    return rc;
}

stfs_status_t stfs_meta_create_attr_write(stfs_meta_context_t *ctx, stfs_meta_create_ctx_t *c,
                                          uint32_t is_dir, uint8_t *attrs, uint32_t cap,
                                          uint32_t stride, uint32_t slot, stfs_file_attrs_t *at_io)
{
    stfs_meta_attr_v2_t v2;
    uint32_t sp;
    stfs_status_t rc;

    if (ctx == NULL || c == NULL || attrs == NULL || at_io == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    sp = (c->special | c->create_special) & STFS_META_ATTR_SPECIAL_MASK;
    memset(&v2, 0, sizeof(v2));
    rc = stfs_meta_attr_v2_create_defaults(&v2, at_io, is_dir, c->umask, c->uid, c->gid, sp,
                                           c->parent_sec);
    if (rc == STFS_OK && c->sd_cluster != 0u) {
        rc = stfs_meta_attr_v2_blob_put_ref(&v2, STFS_META_ATTR_BLOB_SD, c->sd_cluster,
                                            c->sd_bytes, c->sd_crc);
    }
    if (rc == STFS_OK && c->xa_cluster != 0u) {
        rc = stfs_meta_attr_v2_blob_put_ref(&v2, STFS_META_ATTR_BLOB_XATTR, c->xa_cluster,
                                            c->xa_bytes, c->xa_crc);
    }
    if (rc == STFS_OK) { rc = stfs_meta_attr_v2_validate(&v2); }
    if (rc == STFS_OK) { rc = stfs_meta_attrs_area_put_v2(attrs, cap, stride, slot, &v2); }
    if (rc != STFS_OK) { return rc; }
    *at_io = v2.v1;
    return STFS_OK;
}

/** 2026-12-21：读属性 blob 内部实现体（无 guard；写路径继承/指派也用）。 */
stfs_status_t stfs_meta_attr_blob_get_core(stfs_handle_t volume, stfs_handle_t handle, uint32_t which,
                                           uint8_t *buf, uint32_t cap, uint32_t *out_len)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dir_head_t dh;
    stfs_meta_attr_v2_t a;
    stfs_subject_t cs, psubj;
    stfs_cluster_t ref_clu = 0u;
    uint32_t ref_bytes = 0u, ref_crc = 0u, aslot = 0u;
    uint8_t *scratch;
    uint32_t ci = 0u, got = 0u, clusters;
    const uint8_t *pl = NULL;
    stfs_meta_object_head_t oh;
    stfs_status_t rc;

    if (out_len != NULL) { *out_len = 0u; }
    if (ctx == NULL || ctx->obj_scratch == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (which != STFS_META_ATTR_BLOB_SD && which != STFS_META_ATTR_BLOB_XATTR) {
        return STFS_ERR_INVALID_ARG;
    }
    if (buf == NULL && cap != 0u) { return STFS_ERR_INVALID_ARG; }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL ||
        (slot->kind != STFS_META_SLOT_FILE && slot->kind != STFS_META_SLOT_DIR)) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = file_attr_v2_locate(ctx, slot, &psubj, &aslot);
    if (rc != STFS_OK) { return rc; }
    scratch = ctx->obj_scratch;
    rc = stfs_meta_dir_find_chunk_loaded(volume, &psubj, &slot->subject, aslot, &ci,
                                         scratch, &dh, &cs, &got);
    if (rc != STFS_OK) { return rc; }
    memset(&a, 0, sizeof(a));
    rc = stfs_meta_attrs_area_get_v2(scratch + dh.attrs_off, dh.attrs_cap,
                                     stfs_meta_attr_stride_for_version(dh.version),
                                     aslot, NULL, &a);
    if (rc != STFS_OK) { return rc; }
    stfs_meta_attr_v2_blob_get_ref(&a, which, &ref_clu, &ref_bytes, &ref_crc);
    if (ref_clu == 0u) { return STFS_ERR_NOT_FOUND; }
    if (ref_bytes == 0u || ref_bytes > STFS_META_ATTR_BLOB_MAX_BYTES) { return STFS_ERR_CORRUPT; }
    if (out_len != NULL) { *out_len = ref_bytes; }
    if (buf == NULL || cap < ref_bytes) { return STFS_ERR_BUFFER_TOO_SMALL; }
    clusters = stfs_meta_object_clusters_for(ref_bytes, ctx->payload_bytes);
    if (clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) { return STFS_ERR_CORRUPT; }
    memset(&oh, 0, sizeof(oh));
    rc = stfs_meta_object_load(ctx, ref_clu, clusters, (uint32_t)STFS_META_OBJ_ATTR_BLOB,
                               &oh, &pl);
    if (rc != STFS_OK) { return rc; }
    if (oh.payload_len != ref_bytes || stfs_sp_crc32c(pl, ref_bytes) != ref_crc) {
        return STFS_ERR_CORRUPT;          /* 引用与盘上对象不符：坏数据如实报，不截断糊过去 */
    }
    memcpy(buf, pl, ref_bytes);
    (void)cs;
    return STFS_OK;
}

/* 公共读入口（W1B）：有挂起提交组时先 retire 再服务读。 */
stfs_status_t stfs_meta_attr_blob_get(stfs_handle_t volume, stfs_handle_t handle, uint32_t which,
                                      uint8_t *buf, uint32_t cap, uint32_t *out_len)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_status_t rrc;

    if (out_len != NULL) { *out_len = 0u; }
    if (ctx == NULL || ctx->obj_scratch == NULL) { return STFS_ERR_INVALID_HANDLE; }
    /* H-07：参数/句柄校验先于 guard。 */
    if (which != STFS_META_ATTR_BLOB_SD && which != STFS_META_ATTR_BLOB_XATTR) {
        return STFS_ERR_INVALID_ARG;
    }
    if (buf == NULL && cap != 0u) { return STFS_ERR_INVALID_ARG; }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL || (slot->kind != STFS_META_SLOT_FILE && slot->kind != STFS_META_SLOT_DIR)) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rrc = stfs_meta_read_retire_ctx(ctx);
    if (rrc != STFS_OK) { return rrc; }
    return stfs_meta_attr_blob_get_core(volume, handle, which, buf, cap, out_len);
}

/** 2026-12-21：写/清属性 blob（SD / xattr）。
 *  blob 对象先分配+落盘（失败即还簇、记录不动）；属性记录 v2 同事务提交；
 *  提交成功后才回收旧 blob（快照/批守卫交给 release_ref 判）。 */
stfs_status_t stfs_meta_attr_blob_set(stfs_handle_t volume, stfs_handle_t handle, uint32_t which,
                                      const uint8_t *data, uint32_t len,
                                      stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dir_head_t dh, nh;
    stfs_meta_attr_v2_t a;
    stfs_subject_t cs, psubj;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t *acc;             /* H-37：ctx->dir_scratch（原栈 320 B） */
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    stfs_cluster_t old_clu = 0u, new_clu = 0u;
    uint32_t old_bytes = 0u, new_bytes = 0u, new_crc = 0u, aslot = 0u;
    uint32_t ci = 0u, got = 0u, clusters = 0u, stride;
    uint32_t cg_saved = 0u, cg_forced = 0u;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (which != STFS_META_ATTR_BLOB_SD && which != STFS_META_ATTR_BLOB_XATTR) {
        return STFS_ERR_INVALID_ARG;
    }
    if (data == NULL && len != 0u) { return STFS_ERR_INVALID_ARG; }
    if (len > STFS_META_ATTR_BLOB_MAX_BYTES) { return STFS_ERR_NO_SPACE; }
    acc = (stfs_subject_t *)(void *)stfs_meta_ctx_i(ctx)->dir_scratch;
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL ||
        (slot->kind != STFS_META_SLOT_FILE && slot->kind != STFS_META_SLOT_DIR)) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) { return rc; }
    rc = file_attr_v2_locate(ctx, slot, &psubj, &aslot);
    if (rc != STFS_OK) { return rc; }
    buf = ctx->obj_scratch;
    rc = stfs_meta_dir_find_chunk_loaded(volume, &psubj, &slot->subject, aslot, &ci,
                                         buf, &dh, &cs, &got);
    if (rc != STFS_OK) { return rc; }
    if (dh.version == 1u) {
        rc = stfs_meta_dirhead_upgrade_v2(buf, got, buf, got, &nh);
        if (rc != STFS_OK) { return rc; }
        dh = nh;
    } else if (dh.version != STFS_META_DIR_VERSION_V2) {
        return STFS_ERR_CORRUPT;
    }
    stride = stfs_meta_attr_stride_for_version(dh.version);
    if (stride != STFS_META_ATTR_REC_V2_BYTES) { return STFS_ERR_CORRUPT; }
    memset(&a, 0, sizeof(a));
    rc = stfs_meta_attrs_area_get_v2(buf + dh.attrs_off, dh.attrs_cap, stride, aslot, NULL, &a);
    if (rc != STFS_OK) { return rc; }
    stfs_meta_attr_v2_blob_get_ref(&a, which, &old_clu, &old_bytes, NULL);
    if (len != 0u) {
        uint32_t wmark = stfs_meta_ctx_i(ctx)->work_used;
        uint8_t *wbuf;
        uint32_t total;
        stfs_meta_object_desc_t desc;

        clusters = stfs_meta_object_clusters_for(len, ctx->payload_bytes);
        if (clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
            return STFS_ERR_NO_SPACE;
        }
        total = clusters * ctx->payload_bytes;
        if (total / clusters != ctx->payload_bytes) { return STFS_ERR_NO_SPACE; }
        wbuf = (uint8_t *)stfs_meta_work_acquire(ctx, total);
        if (wbuf == NULL) { return STFS_ERR_NO_SPACE; }
        memset(&desc, 0, sizeof(desc));
        desc.kind = (uint32_t)STFS_META_OBJ_ATTR_BLOB;
        desc.id = (uint64_t)slot->subject.a;
        desc.gen = 1u;
        desc.epoch = ctx->ledger.epoch + 1u;
        desc.owner_a = (uint32_t)psubj.a;
        rc = stfs_meta_object_build(&desc, data, len, wbuf, total, ctx->payload_bytes, &clusters);
        if (rc == STFS_OK) {
            rc = stfs_meta_alloc_clusters(ctx, clusters, (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                          &new_clu);
        }
        if (rc == STFS_OK) {
            rc = stfs_meta_object_write_prepared(ctx, new_clu, clusters, wbuf);
        }
        stfs_meta_ctx_i(ctx)->work_used = wmark;
        if (rc != STFS_OK) {
            if (new_clu != 0u) {
                (void)stfs_meta_object_free(ctx, new_clu, clusters);
                new_clu = 0u;
            }
            return rc;
        }
        new_bytes = len;
        new_crc = stfs_sp_crc32c(data, len);
    }
    rc = stfs_meta_attr_v2_blob_put_ref(&a, which, new_clu, new_bytes, new_crc);
    if (rc == STFS_OK) { rc = stfs_meta_attr_v2_validate(&a); }
    if (rc == STFS_OK) {
        rc = stfs_meta_attrs_area_put_v2(buf + dh.attrs_off, dh.attrs_cap, stride, aslot, &a);
    }
    if (rc != STFS_OK) {
        if (new_clu != 0u) { (void)stfs_meta_object_free(ctx, new_clu, clusters); }
        return rc;
    }
    rc = file_cg_precommit(ctx, 2u, &cg_saved, &cg_forced);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &cs, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)psubj.a, 0u, 0u, buf, got);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    file_cg_precommit_end(ctx, cg_saved, cg_forced);
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        if (new_clu != 0u) { (void)stfs_meta_object_free(ctx, new_clu, clusters); }
        return rc;
    }
    if (new_clu != 0u && stfs_meta_cg_pending(ctx) != 0u) {
        (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_BLOB, (uint64_t)new_clu,
                                    (uint64_t)clusters, 0u, 0u);
    }
    if (old_clu != 0u) {
        (void)stfs_meta_attr_blob_release_ref(ctx, old_clu, old_bytes);
    }
    stfs_meta_usn_note(ctx, STFS_META_USN_REASON_BASIC_INFO_CHANGE,
                       (uint64_t)slot->subject.a, (uint64_t)psubj.a, NULL, 0u);
    if (affected != NULL && affected_count != NULL) {
        affected[0] = psubj;
        *affected_count = 1u;
    } else if (affected_count != NULL) {
        *affected_count = 1u;
    }
    return STFS_OK;
}

typedef struct stfs_meta_file_seek_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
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
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (stfs_meta_file_seek_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_file_seek_impl(volume, handle, offset, whence, ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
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
        if (at.size_bytes > (uint64_t)INT64_MAX) {
            return (int64_t)STFS_ERR_INVALID_ARG;  /* 尺寸超出返回域，不静默截成负数 */
        }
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
        if (stfs_meta_subject_read_core(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got,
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


            uint64_t k = 0u;
            uint32_t want = (uint32_t)offset;
            uint32_t vmark = stfs_meta_ctx_i(ctx)->work_used;
            file_map_verify_work_t *vw;

            vw = (file_map_verify_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*vw));
            if (vw == NULL) {
                return (int64_t)STFS_CORRUPT_CODE();
            }
            if (file_map_runs_verify_impl(ctx, &fh, &vw->st, NULL, NULL, NULL, NULL) != STFS_OK) {
                stfs_meta_ctx_i(ctx)->work_used = vmark;
                return (int64_t)STFS_CORRUPT_CODE();
            }
            file_map_stream_init(&vw->st, ctx, fh.map_blk, fh.block_count);
            for (;;) {
                stfs_cluster_t rf = 0u;
                uint32_t rl = 0u;
                uint32_t has = 0u;
                stfs_status_t src = file_map_stream_next(&vw->st, &rf, &rl, &has);

                if (src != STFS_OK) {
                    stfs_meta_ctx_i(ctx)->work_used = vmark;
                    return (int64_t)STFS_CORRUPT_CODE();
                }
                if (has == 0u) { break; }
                /* ★ I4（稀疏）：洞段没有簇号 ⇒ 不参与"按簇号找文件偏移"（否则 NONE 与 want 比较无意义） */
                if (file_run_is_hole(rf) == 0u &&
                    (uint64_t)want >= (uint64_t)rf && (uint64_t)want < (uint64_t)rf + (uint64_t)rl) {
                    uint64_t blk = k + ((uint64_t)want - (uint64_t)rf);

                    stfs_meta_ctx_i(ctx)->work_used = vmark;
                    return (int64_t)((uint64_t)blk * (uint64_t)cap);
                }
                k += (uint64_t)rl;
            }
            stfs_meta_ctx_i(ctx)->work_used = vmark;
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
    if (offset > 0 && base > INT64_MAX - offset) {
        return (int64_t)STFS_ERR_INVALID_ARG;      /* base+offset 有符号溢出 ⇒ 拒（不 UB 回绕） */
    }
    if (offset < 0 && base < INT64_MIN - offset) {
        return (int64_t)STFS_ERR_INVALID_ARG;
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
static void file_map_cache_invalidate(stfs_meta_context_t *ctx, stfs_cluster_t map_blk);
static void file_map_cache_store(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                 const file_map_shard_t *sh);
static void file_map_cache_store_parts(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                       uint32_t used, uint32_t n,
                                       const stfs_cluster_t *first, const uint32_t *len,
                                       uint32_t trailer_has, uint32_t flags,
                                       stfs_cluster_t next_blk, uint32_t shard_index,
                                       uint32_t runs_before);

static stfs_status_t file_map_trailer_store(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                           uint32_t flags, stfs_cluster_t next_blk,
                                           uint32_t shard_index, uint32_t runs_before)
{
    uint8_t tr[FILE_MAP_TRAILER_BYTES];

    if (ctx->payload_bytes < FILE_MAP_TRAILER_BYTES) {
        STFS_RET_CORRUPT();
    }
    file_map_cache_invalidate(ctx, map_blk);
    file_map_trailer_put(tr, flags, next_blk, shard_index, runs_before);
    /* 部分写 ⇒ 本层读-改-写并重算 30 层簇头 CRC（与块头/数据部分写同一路径 ✓） */
    return file_block_io(ctx, map_blk, ctx->payload_bytes - FILE_MAP_TRAILER_BYTES,
                         FILE_MAP_TRAILER_BYTES, NULL, tr, 0u);
}

/*
 * ★ 2026-12-21（拆 256 段内存墙）· 段表链**流式发射器**：
 *   盘上段表本来就是分片链（每片 ≤128 段，链长只受盘空间约束）；旧实现要求调用方先给出整张段表数组，
 *   于是每条写路径都得按定长 256 段缓冲 ⇒ 段数一过 256 就整链重排。这里改成**有界内存**的增量发射：
 *   调用方按块序 push_run（自动做「洞+洞合并 / 数据物理邻接合并」），片满即写出并串好 next；
 *   正在填的片只占一个 file_map_shard 缓冲（~1.6 KiB）。段数上限 = 盘空间（不再有固定常量上限）。
 *
 * 链合法性判据与旧实现逐条相同（设计说明§5）：A LAST⇔next==0；B flags 只允许 bit0；
 *   C shard_index 自 0 严格 +1；D runs_before == 前序段数之和；E/F 全链 Σ段长==block_count。
 *   CoW：写新块、不碰旧链；失败时 abort 把已写片块（与可选的已登记数据段）全部归还。
 */
typedef struct file_map_emit {
    stfs_meta_context_t *ctx;
    stfs_cluster_t head;          /* 已写出片链的链首（首片写出后才非 0） */
    stfs_cluster_t cur_blk;       /* 正在填/待写的当前分片块簇号（0 = 尚未申请） */
    uint32_t cur_blk_fresh;       /* 1 = cur_blk 是本次新分配（未写过）的分片簇：写路径的唯一合法输入。
                                   * H-24：只描述 em->cur_blk；next_blk 的 fresh 走局部 next_fresh，
                                   * 由 alloc_shard 的 out_fresh 报告，不再与 next 共享本标志。 */
    uint32_t shard_index;         /* 当前分片序号（自 0 起） */
    uint64_t runs_before;         /* 已写出分片的段数之和 */
    uint32_t n;                   /* 当前分片已缓冲段数（1..128） */
    uint32_t shards_written;      /* 已成功写出的分片数（abort 遍历上界） */
    uint32_t has_hole;            /* 已推入的段里是否有洞段（决定 SPARSE 标志同口） */
    uint32_t total_runs;          /* 归并后已推送的段数（诊断/自检用） */
    stfs_cluster_t first_first;   /* 首段首簇（= 新文件头 first_blk；洞居首时为 NONE） */
    stfs_cluster_t first[STFS_META_MAP_MAX_RUNS];
    uint32_t len[STFS_META_MAP_MAX_RUNS];
    uint8_t mrec[STFS_META_FILE_MAP_BYTES];
    uint8_t mcomb[STFS_META_FILE_BLOCKHEAD_BYTES + STFS_META_FILE_MAP_BYTES];
    /* 2026-12-21 hot-stack：abort 遍历片链的 scratch 放 work（原局部 1688B 栈帧）。 */
    file_map_shard_t sh;
    /* task-17② W2 后续：相邻新映射分片合并成一次设备写（4/8 片一批，工作区缓冲；
     * 分配不连续/取不到缓冲时退回逐片路径）。 */
    stfs_cluster_t batch_first;
    uint32_t batch_n;
    uint32_t batch_max;
    uint32_t batch_mark;
    uint8_t *batch_buf;
    /* task-17①c-2：旧映射链校验与段收集并入同一遍 emit 扫描（判据 A–F 由
     * file_map_stream_next/file_map_iter_next 逐片判；这里补首段同头、相邻不可再并、
     * Σ段长==block_count、洞⇔SPARSE 同口，全部在写出任何新映射分片/提交之前判）。 */
    const stfs_meta_file_head_t *old_fh;
    uint64_t old_total;
    uint64_t old_runs;
    stfs_cluster_t old_pf;
    uint32_t old_pl;
    uint32_t old_has_hole;
    uint32_t old_done;
} file_map_emit_t;

/* 行数上限保护：abort 的片链遍历只可能有「已写出片数 + 当前未写片」那么长。 */

static void file_map_emit_init(file_map_emit_t *em, stfs_meta_context_t *ctx)
{
    memset(em, 0, sizeof(*em));
    em->ctx = ctx;
}

/* task-19（H-01）诊断开关：非 0 时单分片整簇写故意退回旧两写路径（A/B 与等价性回归用；默认 0）。 */
unsigned g_stfs_dbg_emit_force_twowrite = 0u;

static stfs_status_t file_map_emit_alloc_shard(file_map_emit_t *em, stfs_cluster_t *out_blk,
                                               uint32_t *out_fresh)
{
    stfs_cluster_t blk = 0u;
    stfs_status_t rc;

    stfs_debug_site = "map-alloc";
    *out_blk = 0u;
    *out_fresh = 0u;
    rc = stfs_meta_alloc_clusters(em->ctx, 1u, (uint32_t)STFS_ST_PURPOSE_NORMAL, &blk);
    if (rc != STFS_OK) { return rc; }
    rc = file_hold_extent(em->ctx, blk, 1u);
    if (rc != STFS_OK) {
        (void)stfs_meta_object_free(em->ctx, blk, 1u);
        return rc;
    }
    file_map_cache_invalidate(em->ctx, blk);
    *out_blk = blk;
    *out_fresh = 1u;   /* H-10/H-24：新分配分片簇必为未写过；由调用方连同新 blk 一起赋给 current 标志 */
    return STFS_OK;
}

/* task-19（H-01）：本函数**只用于新分配、从未写过的分片簇**（cur_blk_fresh）。
 * 整簇直写会把分片尾部余量区（块头+NRUN+记录之后的零区 + 32B trailer）一次落成零填充；
 * 旧两写路径的 record 写同样按整簇零填充，但若将来把本函数用于**原地重写已写簇**，
 * 余量区里可能残留旧 trailer/旧记录字节 —— 此时整簇写会清零余量，不再与旧两写逐字等价
 * （且 CoW 语义也被破坏）。发现这种用法 ⇒ 直接 CORRUPT，不静默写。 */
static stfs_status_t file_map_emit_write_shard(file_map_emit_t *em, stfs_cluster_t blk,
                                               uint32_t is_last, stfs_cluster_t next_blk,
                                               uint32_t shard_index, uint64_t runs_before)
{
    uint8_t mhdr[STFS_META_FILE_BLOCKHEAD_BYTES];
    uint32_t enc;
    stfs_st_io_result_t mres;
    stfs_status_t rc;
    uint8_t *full;
    uint32_t mark = stfs_meta_ctx_i(em->ctx)->work_used;
    uint32_t trflags = (is_last != 0u) ? (uint32_t)FILE_MAP_TR_FLAG_LAST : 0u;
    stfs_cluster_t trnext = (is_last != 0u) ? 0u : next_blk;

    if (em->n == 0u || em->n > (uint32_t)STFS_META_MAP_MAX_RUNS || runs_before > 0xffffffffull) {
        STFS_RET_CORRUPT();
    }
    g_stfs_dbg_emit_shard_calls++;
    if (em->cur_blk_fresh == 0u || blk == 0u || blk != em->cur_blk) {
        STFS_RET_CORRUPT();   /* 只许写新分配的分片簇（见函数头注释） */
    }
    file_map_cache_invalidate(em->ctx, blk);
    stfs_debug_map_blk = (unsigned long long)blk;
    stfs_debug_map_n = em->n;
    stfs_debug_map_first_lo = (unsigned int)(em->first[0] & 0xFFFFFFFFull);
    stfs_debug_map_len0 = em->len[0];
    enc = file_map_encode(em->mrec, (uint32_t)sizeof(em->mrec), em->first, em->len, em->n);
    if (enc == 0u || (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + enc > em->ctx->payload_bytes) {
        STFS_RET_CORRUPT();
    }
    file_blockhead_put(mhdr, FILE_BH_V2, 0u, enc, (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST);
    memset(&mres, 0, sizeof(mres));
    mres.struct_size = (uint32_t)sizeof(mres);
    /* task-17①c：一份映射分片（块头+NRUN+余量零+末尾 32B trailer）**一次整簇写**。
     * 原实现先写 块头+NRUN，再 file_map_trailer_store 对同一簇做 32B 部分写
     * （30 层 RMW ⇒ 同簇第二次设备写 + 读）。完整载荷直写与两次写盘上字节逐字相同
     * （余量区原就是零），但每片少 1 次设备写（多片链每笔写放大直接降 S 笔）。
     * 工作区取不到整簇缓冲 ⇒ 退回原两写路径（行为不变）。 */
    full = (g_stfs_dbg_emit_force_twowrite == 0u)
               ? (uint8_t *)stfs_meta_work_acquire(em->ctx, em->ctx->payload_bytes) : NULL;
    if (full != NULL && em->ctx->payload_bytes >= FILE_MAP_TRAILER_BYTES) {
        memset(full, 0, (size_t)em->ctx->payload_bytes);
        memcpy(full, mhdr, (size_t)STFS_META_FILE_BLOCKHEAD_BYTES);
        memcpy(full + STFS_META_FILE_BLOCKHEAD_BYTES, em->mrec, (size_t)enc);
        file_map_trailer_put(full + (size_t)em->ctx->payload_bytes - (size_t)FILE_MAP_TRAILER_BYTES,
                             trflags, trnext, shard_index, (uint32_t)runs_before);
        stfs_debug_site = "map-wr";
        rc = stfs_st_cluster_write_headed(em->ctx->storage_handle, blk, NULL, 0u,
                                          full, em->ctx->payload_bytes,
                                          (uint32_t)STFS_ST_PURPOSE_NORMAL, &mres);
        stfs_meta_ctx_i(em->ctx)->work_used = mark;
        if (rc == STFS_OK) {
            /* 不在栈上构造 file_map_shard_t（≈3.4KB；驱动构建 -Wframe-larger-than=2048）：
             * 直接按字段填进 cache 槽位。 */
            file_map_cache_store_parts(em->ctx, blk, enc, em->n, em->first, em->len,
                                       1u, trflags, trnext, shard_index, (uint32_t)runs_before);
            stfs_debug_site = "map-ok";
            em->cur_blk_fresh = 0u;   /* H-10：本分片簇已写出，不再 fresh */
        }
        return rc;
    }
    if (full != NULL) { stfs_meta_ctx_i(em->ctx)->work_used = mark; }
    memcpy(em->mcomb, mhdr, (size_t)STFS_META_FILE_BLOCKHEAD_BYTES);
    memcpy(em->mcomb + STFS_META_FILE_BLOCKHEAD_BYTES, em->mrec, (size_t)enc);
    stfs_debug_site = "map-wr";
    rc = stfs_st_cluster_write_headed(em->ctx->storage_handle, blk, NULL, 0u,
                                      em->mcomb, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + enc,
                                      (uint32_t)STFS_ST_PURPOSE_NORMAL, &mres);
    if (rc != STFS_OK) { return rc; }
    stfs_debug_site = "map-trl";
    rc = file_map_trailer_store(em->ctx, blk, trflags, trnext, shard_index,
                                (uint32_t)runs_before);
    if (rc == STFS_OK) {
        file_map_cache_store_parts(em->ctx, blk, enc, em->n, em->first, em->len,
                                   1u, trflags, trnext, shard_index, (uint32_t)runs_before);
        stfs_debug_site = "map-ok";
        em->cur_blk_fresh = 0u;   /* H-10：两写路径全部写完，不再 fresh */
    }
    return rc;
}

/* task-17② W2 后续：相邻新映射分片合并写。工作区缓冲布局 = [staging max_n*cs][datas max_n*cap][heads max_n*16]；
 * 仅在分配到的分片簇连续时同批写出；不连续/取不到缓冲 ⇒ 逐片写（旧路径，行为不变）。
 * abort 时未写出的 pending 批按 batch_first..+batch_n 归还。 */
static void file_map_emit_batch_release(file_map_emit_t *em)
{
    if (em->batch_buf != NULL) {
        stfs_meta_ctx_i(em->ctx)->work_used = em->batch_mark;
        em->batch_buf = NULL;
        em->batch_max = 0u;
    }
}

static void file_map_emit_batch_try(file_map_emit_t *em)
{
    uint32_t want;
    uint32_t cap2;
    uint32_t cs;

    if (em->batch_buf != NULL || em->ctx == NULL) { return; }
    if (g_stfs_dbg_emit_force_twowrite != 0u) { return; }   /* 诊断：连批写也关掉，逼出 write_shard 旧两写路径 */
    if (em->ctx->payload_bytes < STFS_META_FILE_BLOCKHEAD_BYTES + FILE_MAP_TRAILER_BYTES) { return; }
    cap2 = em->ctx->payload_bytes - STFS_META_FILE_BLOCKHEAD_BYTES;
    cs = em->ctx->payload_bytes + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
    for (want = 8u; want >= 2u; want >>= 1) {
        uint32_t need = want * (cs + cap2 + (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES);
        uint32_t mark = stfs_meta_ctx_i(em->ctx)->work_used;
        uint8_t *buf = (uint8_t *)stfs_meta_work_acquire(em->ctx, need);

        if (buf != NULL) {
            em->batch_buf = buf;
            em->batch_max = want;
            em->batch_mark = mark;
            em->batch_n = 0u;
            em->batch_first = 0u;
            g_stfs_dbg_emit_batch_max = want;   /* H-09/H-26⑤：最近一次成功取得的批档（8/4/2；失败不改此值） */
            return;
        }
    }
}

static stfs_status_t file_map_emit_batch_write(file_map_emit_t *em)
{
    stfs_st_io_result_t mres;
    stfs_status_t rc;
    uint32_t cap2, cs;
    uint8_t *staging, *datas, *heads;

    if (em->batch_n == 0u) { return STFS_OK; }
    if (em->batch_buf == NULL) { STFS_RET_CORRUPT(); }
    g_stfs_dbg_emit_batch_calls++;
    cap2 = em->ctx->payload_bytes - STFS_META_FILE_BLOCKHEAD_BYTES;
    cs = em->ctx->payload_bytes + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
    staging = em->batch_buf;
    datas = staging + (size_t)em->batch_max * cs;
    heads = datas + (size_t)em->batch_max * cap2;
    memset(&mres, 0, sizeof(mres));
    mres.struct_size = (uint32_t)sizeof(mres);
    stfs_debug_site = "map-wr";
    rc = stfs_st_write_clusters_headed(em->ctx->storage_handle, em->batch_first,
                                       em->batch_n, heads,
                                       (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, datas, cap2,
                                       staging, em->batch_max * cs,
                                       (uint32_t)STFS_ST_PURPOSE_NORMAL, &mres);
    if (rc != STFS_OK) { return rc; }
    if (em->head == 0u) { em->head = em->batch_first; }
    em->shards_written += em->batch_n;
    g_stfs_dbg_emit_batch_clusters += (unsigned long long)em->batch_n;
    em->batch_n = 0u;
    em->batch_first = 0u;
    stfs_debug_site = "map-ok";
    return STFS_OK;
}

static stfs_status_t file_map_emit_batch_queue(file_map_emit_t *em, stfs_cluster_t blk,
                                               uint32_t trflags, stfs_cluster_t trnext,
                                               uint32_t shard_index, uint32_t runs_before)
{
    uint32_t cap2, cs, enc;
    uint8_t mhdr[STFS_META_FILE_BLOCKHEAD_BYTES];
    uint8_t *datas, *heads, *d;
    stfs_status_t rc;

    if (em->n == 0u || em->n > (uint32_t)STFS_META_MAP_MAX_RUNS) { STFS_RET_CORRUPT(); }
    if (em->cur_blk_fresh == 0u || blk == 0u || blk != em->cur_blk) {
        STFS_RET_CORRUPT();   /* 同 write_shard：只许新分配分片簇 */
    }
    if (em->batch_buf == NULL) {
        file_map_emit_batch_try(em);
        if (em->batch_buf == NULL) { return STFS_ERR_BUFFER_TOO_SMALL; }
    }
    if (em->batch_n != 0u &&
        (em->batch_n >= em->batch_max || blk != em->batch_first + em->batch_n)) {
        rc = file_map_emit_batch_write(em);
        if (rc != STFS_OK) { return rc; }
    }
    if (em->batch_n == 0u) { em->batch_first = blk; }
    cap2 = em->ctx->payload_bytes - STFS_META_FILE_BLOCKHEAD_BYTES;
    cs = em->ctx->payload_bytes + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
    enc = file_map_encode(em->mrec, (uint32_t)sizeof(em->mrec), em->first, em->len, em->n);
    if (enc == 0u || (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + enc > em->ctx->payload_bytes ||
        cap2 < FILE_MAP_TRAILER_BYTES) {
        STFS_RET_CORRUPT();
    }
    file_map_cache_invalidate(em->ctx, blk);
    stfs_debug_map_blk = (unsigned long long)blk;
    stfs_debug_map_n = em->n;
    stfs_debug_map_first_lo = (unsigned int)(em->first[0] & 0xFFFFFFFFull);
    stfs_debug_map_len0 = em->len[0];
    datas = em->batch_buf + (size_t)em->batch_max * cs;
    heads = datas + (size_t)em->batch_max * cap2;
    file_blockhead_put(mhdr, FILE_BH_V2, 0u, enc, (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST);
    memcpy(heads + (size_t)em->batch_n * STFS_META_FILE_BLOCKHEAD_BYTES, mhdr,
           (size_t)STFS_META_FILE_BLOCKHEAD_BYTES);
    d = datas + (size_t)em->batch_n * cap2;
    memset(d, 0, (size_t)cap2);
    memcpy(d, em->mrec, (size_t)enc);
    file_map_trailer_put(d + (size_t)cap2 - FILE_MAP_TRAILER_BYTES,
                         trflags, trnext, shard_index, runs_before);
    /* task-17②：新写出的映射分片内容不可变（CoW）⇒ 直接放进 map-shard LRU：下一笔写/读
     * 不必再从设备重读全部新分片（VM 随机 4K 写 MapShardRd 11.8/写 → 大降）。失败回收时
     * 簇归还走 file_map_cache_on_free 自动作废这些条目。 */
    file_map_cache_store_parts(em->ctx, blk, enc, em->n, em->first, em->len,
                               1u, trflags, trnext, shard_index, runs_before);
    em->batch_n += 1u;
    return STFS_OK;
}

/* 写出当前分片：is_last != 0 ⇒ 末片（LAST、next=0）；否则先申请下一片并把 next 串上。 */
static stfs_status_t file_map_emit_flush(file_map_emit_t *em, uint32_t is_last)
{
    stfs_status_t rc;
    stfs_cluster_t next_blk = 0u;
    uint32_t next_fresh = 0u;

    if (em->n == 0u) {
        /* H-09/H-26③：正常路径不可达（push 满 128 才 flush；finish 仅在有 runs 时 flush）。
         * 防御：非末片 n==0 只排空 pending 批；若 is_last 且还有 head/batch/cur_blk，说明链尾缺 LAST
         * 或会漏释放 cur_blk ⇒ 直接 CORRUPT（拒绝产出无 LAST 的坏链；调用方 abort 统一回收）。 */
        if (is_last != 0u) {
            if (em->batch_n != 0u || em->cur_blk != 0u || em->head != 0u) { STFS_RET_CORRUPT(); }
            return STFS_OK;
        }
        return file_map_emit_batch_write(em);
    }
    /* H-24①：不变量——进入 flush 且已有当前片（cur_blk != 0）时，它必须是**从未写出**的新分配簇
     * （cur_blk_fresh == 1；write_shard/batch_queue 的唯一合法输入）。current 写出后 fresh 当场清 0，
     * 下一片的 fresh 由 alloc_shard 经独立局部变量带过来（不共享一个 current/next 标志）。
     * 这里显式断言：违反即结构不成立 ⇒ CORRUPT，不猜着写盘。 */
    if (em->cur_blk != 0u && em->cur_blk_fresh == 0u) {
        STFS_RET_CORRUPT();
    }
    if (em->cur_blk == 0u) {
        uint32_t cur_fresh = 0u;
        rc = file_map_emit_alloc_shard(em, &em->cur_blk, &cur_fresh);
        if (rc != STFS_OK) { return rc; }
        em->cur_blk_fresh = cur_fresh;
    }
    if (is_last == 0u) {
        rc = file_map_emit_alloc_shard(em, &next_blk, &next_fresh);
        if (rc != STFS_OK) { return rc; }
        file_map_emit_batch_try(em);
        if (em->batch_buf != NULL) {
            rc = file_map_emit_batch_queue(em, em->cur_blk, 0u, next_blk,
                                           em->shard_index, (uint32_t)em->runs_before);
            if (rc != STFS_OK) {
                file_free_new_extent(em->ctx, next_blk, 1u);
                return rc;
            }
            em->runs_before += (uint64_t)em->n;
            em->n = 0u;
            em->shard_index += 1u;
            em->cur_blk = next_blk;
            em->cur_blk_fresh = next_fresh;   /* H-24：next_blk 的 fresh 独立带过来，不共享当前片标志 */
            return STFS_OK;
        }
        rc = file_map_emit_write_shard(em, em->cur_blk, 0u, next_blk, em->shard_index,
                                       em->runs_before);
        if (rc != STFS_OK) {
            file_free_new_extent(em->ctx, next_blk, 1u);
            return rc;
        }
        if (em->head == 0u) { em->head = em->cur_blk; }
        em->shards_written += 1u;
        em->runs_before += (uint64_t)em->n;
        em->n = 0u;
        em->shard_index += 1u;
        em->cur_blk = next_blk;
        em->cur_blk_fresh = next_fresh;   /* H-24：当前片已写出（write_shard 清零）；next 用独立 next_fresh */
        return STFS_OK;
    }
    file_map_emit_batch_try(em);
    if (em->batch_buf != NULL) {
        rc = file_map_emit_batch_queue(em, em->cur_blk, (uint32_t)FILE_MAP_TR_FLAG_LAST, 0u,
                                       em->shard_index, (uint32_t)em->runs_before);
        if (rc != STFS_OK) { return rc; }
        em->runs_before += (uint64_t)em->n;
        em->n = 0u;
        em->cur_blk = 0u;
        em->cur_blk_fresh = 0u;   /* H-10：末片已入批；批写出后不再 fresh */
        return file_map_emit_batch_write(em);
    }
    rc = file_map_emit_write_shard(em, em->cur_blk, 1u, 0u, em->shard_index, em->runs_before);
    if (rc != STFS_OK) { return rc; }
    if (em->head == 0u) { em->head = em->cur_blk; }
    em->shards_written += 1u;
    em->runs_before += (uint64_t)em->n;
    em->n = 0u;
    em->cur_blk = 0u;
    return STFS_OK;
}

/* 按块序追加一段（与 file_map_merge_adjacent 同一归并规则）：洞+洞并、数据物理邻接并。 */
static stfs_status_t file_map_emit_push(file_map_emit_t *em, stfs_cluster_t first, uint32_t len)
{
    stfs_status_t rc;

    if (len == 0u) { return STFS_OK; }
    if (em->n != 0u) {
        uint32_t lh = (file_run_is_hole(em->first[em->n - 1u]) != 0u) ? 1u : 0u;
        uint32_t nh = (file_run_is_hole(first) != 0u) ? 1u : 0u;

        if (lh != 0u && nh != 0u) {
            em->len[em->n - 1u] += len;
            return STFS_OK;
        }
        if (lh == 0u && nh == 0u && em->first[em->n - 1u] + em->len[em->n - 1u] == first) {
            em->len[em->n - 1u] += len;
            return STFS_OK;
        }
    }
    if (file_run_is_hole(first) != 0u) { em->has_hole = 1u; }
    if (em->n == (uint32_t)STFS_META_MAP_MAX_RUNS) {
        rc = file_map_emit_flush(em, 0u);
        if (rc != STFS_OK) { return rc; }
    }
    if (em->cur_blk == 0u) {
        uint32_t cur_fresh = 0u;
        rc = file_map_emit_alloc_shard(em, &em->cur_blk, &cur_fresh);
        if (rc != STFS_OK) { return rc; }
        em->cur_blk_fresh = cur_fresh;   /* H-10/H-24：fresh 由分配点报告，随 current 赋值写入 */
    }
    em->first[em->n] = first;
    em->len[em->n] = len;
    em->n += 1u;
    em->total_runs += 1u;
    if (em->total_runs == 1u) { em->first_first = first; }
    return STFS_OK;
}

static stfs_status_t file_map_emit_finish(file_map_emit_t *em, stfs_cluster_t *out_map_blk)
{
    stfs_status_t rc;

    if (out_map_blk == NULL) { return STFS_ERR_INVALID_ARG; }
    *out_map_blk = 0u;
    if (em->n == 0u && em->head == 0u && em->batch_n == 0u) {
        STFS_RET_CORRUPT();               /* 空段表 ⇒ 链结构不成立（防御：上游 nblocks ≥ 1） */
    }
    rc = file_map_emit_flush(em, 1u);
    if (rc != STFS_OK) { return rc; }
    file_map_emit_batch_release(em);
    if (em->head == 0u) { STFS_RET_CORRUPT(); }
    *out_map_blk = em->head;
    return STFS_OK;
}

/* 失败回收：归还已写片块 + 当前未写片块；free_runs != 0 时连它们登记的**新**数据段一并归还
 *   （只用于「整链重排」这种新映射里全是新数据簇的场景；append/overwrite 用 0，数据段另由段日志归还）。 */
static void file_map_emit_abort(file_map_emit_t *em, uint32_t free_runs)
{
    stfs_cluster_t blk = em->head;
    uint32_t guard = 0u;
    uint32_t i;
    uint32_t pend_n = em->batch_n;
    stfs_cluster_t pend_first = em->batch_first;

    if (em->batch_n != 0u) {
        /* 尚未写出的 pending 批（连续 batch_first..+batch_n）直接归还。 */
        uint32_t q;

        for (q = 0u; q < em->batch_n; q++) {
            file_free_new_extent(em->ctx, em->batch_first + (stfs_cluster_t)q, 1u);
        }
        em->batch_n = 0u;
        em->batch_first = 0u;
    }
    while (blk != 0u && guard <= em->shards_written + 2u) {
        stfs_cluster_t next;
        stfs_status_t rc;

        guard += 1u;
        if (blk == em->cur_blk) {
            file_free_new_extent(em->ctx, blk, 1u);
            em->cur_blk = 0u;
            blk = 0u;
            break;
        }
        rc = file_map_shard_read(em->ctx, blk, &em->sh);
        if (rc == STFS_OK && free_runs != 0u) {
            for (i = 0u; i < em->sh.n; i++) {
                if (file_run_is_hole(em->sh.first[i]) == 0u) {
                    file_free_new_extent(em->ctx, em->sh.first[i], em->sh.len[i]);
                }
            }
        }
        next = (rc == STFS_OK) ? em->sh.next_blk : 0u;
        /* 批路径下已写分片的 next 可能指向 pending 批或当前未写片（它们不在盘上、
         * 由上面的 pend 循环 / cur_blk 回收）⇒ 链遍历到此为止，绝不二次归还。 */
        if (next != 0u && next == em->cur_blk) { next = 0u; }
        if (next != 0u && pend_n != 0u && next >= pend_first &&
            (uint64_t)(next - pend_first) < (uint64_t)pend_n) {
            next = 0u;
        }
        file_free_new_extent(em->ctx, blk, 1u);
        blk = next;
    }
    if (em->cur_blk != 0u) {
        file_free_new_extent(em->ctx, em->cur_blk, 1u);
        em->cur_blk = 0u;
    }
    if (free_runs != 0u) {
        for (i = 0u; i < em->n; i++) {
            if (file_run_is_hole(em->first[i]) == 0u) {
                file_free_new_extent(em->ctx, em->first[i], em->len[i]);
            }
        }
    }
    em->head = 0u;
    em->n = 0u;
    em->shards_written = 0u;
    file_map_emit_batch_release(em);
}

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
/* ==========================================================================
 * 2026-12-30（R1/P4）：map-shard LRU（16 槽，每槽 2048 B 私有区 = ctx.file_map_cache）。
 * 2026-12-31（task-17①a）：16→64 槽（每槽仍 2048 B 私有区 = 131072 B）：128MiB 文件
 *   段表约 32 片，16 槽装不下 ⇒ 每次从链首走查全 miss；64 槽覆盖常见大文件分片数。
 *   键 = (map_blk, map_epoch)；命中返回**已由唯一实现校验通过**的 file_map_shard_t，
 *   跳过一次设备读但不跳过后续 iter/validate 的 A–F/分配检查。失败不缓存。
 *   失效：对象释放按簇范围清（stfs_meta_file_map_cache_on_free）；回滚/中止/批丢弃/
 *   重挂载由 map_epoch 前进整表失效；无关提交不 bump（并发读跨写提交存活）。
 * ========================================================================== */
#define FILE_MAP_CACHE_SLOTS 64u
#define FILE_MAP_CACHE_BYTES 131072u
typedef struct file_map_cache_ent {
    stfs_cluster_t blk;
    uint64_t       epoch;
    uint64_t       lru;
    uint32_t       valid;
    uint32_t       pad;
    file_map_shard_t sh;
} file_map_cache_ent_t;
STFS_STATIC_ASSERT(sizeof(file_map_cache_ent_t) * FILE_MAP_CACHE_SLOTS <= FILE_MAP_CACHE_BYTES,
                   "file_map_cache 私有区必须装得下 64 个 map-shard 缓存项");

static file_map_cache_ent_t *file_map_cache_tbl(stfs_meta_context_t *ctx)
{
    return (file_map_cache_ent_t *)(void *)stfs_meta_ctx_i(ctx)->file_map_cache;
}

/* 单调 LRU 时钟；u32 回绕时把既有 lru 归一为 0 再从头计时（不改变相对热度排序的语义）。 */
static uint64_t file_map_clock_tick(stfs_meta_context_t *ctx)
{
    stfs_meta_ctx_internal_t *ci = stfs_meta_ctx_i(ctx);

    if (ci->map_clock == 0xFFFFFFFFu) {
        file_map_cache_ent_t *t = file_map_cache_tbl(ctx);
        uint32_t k;
        for (k = 0u; k < FILE_MAP_CACHE_SLOTS; k++) { t[k].lru = 0u; }
        ci->map_clock = 0u;
    }
    ci->map_clock += 1u;
    return (uint64_t)ci->map_clock;
}

static file_map_cache_ent_t *file_map_cache_lookup(stfs_meta_context_t *ctx,
                                                  stfs_cluster_t map_blk)
{
    stfs_meta_ctx_internal_t *ci;
    file_map_cache_ent_t *tbl;
    uint32_t i;

    if (ctx == NULL) { return NULL; }
    ci = stfs_meta_ctx_i(ctx);
    tbl = file_map_cache_tbl(ctx);
    for (i = 0u; i < FILE_MAP_CACHE_SLOTS; i++) {
        if (tbl[i].valid != 0u && tbl[i].blk == map_blk && tbl[i].epoch == ci->map_epoch) {
            tbl[i].lru = file_map_clock_tick(ctx);
            return &tbl[i];
        }
    }
    return NULL;
}

/* H-12/b1319：按标量字段直接填 cache 槽位，避免调用方在栈上放 file_map_shard_t
 * （≈3.4KB，超过驱动共享构建 -Wframe-larger-than=2048）。 */
static void file_map_cache_store_parts(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                       uint32_t used, uint32_t n,
                                       const stfs_cluster_t *first, const uint32_t *len,
                                       uint32_t trailer_has, uint32_t flags,
                                       stfs_cluster_t next_blk, uint32_t shard_index,
                                       uint32_t runs_before)
{
    stfs_meta_ctx_internal_t *ci;
    file_map_cache_ent_t *tbl;
    file_map_shard_t *dst;
    uint32_t i, victim = 0u;
    uint64_t oldest;

    if (ctx == NULL || first == NULL || len == NULL || n == 0u ||
        n > (uint32_t)STFS_META_MAP_MAX_RUNS) { return; }
    ci = stfs_meta_ctx_i(ctx);
    tbl = file_map_cache_tbl(ctx);
    oldest = tbl[0].lru;
    for (i = 0u; i < FILE_MAP_CACHE_SLOTS; i++) {
        if (tbl[i].valid == 0u) { victim = i; oldest = 0u; break; }
        if (tbl[i].lru < oldest) { oldest = tbl[i].lru; victim = i; }
    }
    tbl[victim].valid = 0u;
    tbl[victim].blk = map_blk;
    tbl[victim].epoch = ci->map_epoch;
    tbl[victim].lru = file_map_clock_tick(ctx);
    dst = &tbl[victim].sh;
    memset(dst, 0, sizeof(*dst));
    dst->blk = map_blk;
    dst->used = used;
    dst->n = n;
    memcpy(dst->first, first, (size_t)n * sizeof(dst->first[0]));
    memcpy(dst->len, len, (size_t)n * sizeof(dst->len[0]));
    dst->trailer_has = trailer_has;
    dst->flags = flags;
    dst->next_blk = next_blk;
    dst->shard_index = shard_index;
    dst->runs_before = runs_before;
    dst->reserved = 0u;
    tbl[victim].valid = 1u;
}

static void file_map_cache_store(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                  const file_map_shard_t *sh)
{
    if (sh == NULL) { return; }
    file_map_cache_store_parts(ctx, map_blk, sh->used, sh->n, sh->first, sh->len,
                               sh->trailer_has, sh->flags, sh->next_blk,
                               sh->shard_index, sh->runs_before);
}

static void file_map_dir_invalidate_all(stfs_meta_context_t *ctx);

/* 对象释放后：map 簇落到 [first, first+count) 的缓存项一律作废（belt）。 */
void stfs_meta_file_map_cache_on_free(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                      uint32_t count)
{
    file_map_cache_ent_t *tbl;
    uint32_t i;

    if (ctx == NULL || count == 0u) { return; }
    tbl = file_map_cache_tbl(ctx);
    for (i = 0u; i < FILE_MAP_CACHE_SLOTS; i++) {
        if (tbl[i].valid != 0u && tbl[i].blk >= first &&
            (uint64_t)(tbl[i].blk - first) < (uint64_t)count) {
            tbl[i].valid = 0u;
            g_stfs_dbg_mapshard_inv++;
        }
    }
    file_map_dir_invalidate_all(ctx);   /* 释放区间可能落在任何链上：目录缓存整表作废 */
}

void stfs_meta_file_map_cache_flush(stfs_meta_context_t *ctx)
{
    file_map_cache_ent_t *tbl;
    uint32_t i;

    if (ctx == NULL) { return; }
    tbl = file_map_cache_tbl(ctx);
    for (i = 0u; i < FILE_MAP_CACHE_SLOTS; i++) { tbl[i].valid = 0u; }
    file_map_dir_invalidate_all(ctx);
}

/* ==========================================================================
 * 2026-12-31（task-17①b）：逻辑块→分片目录缓存。
 *   file_map_dir_chain 记录一条段表链上每片的 {簇号, 该片之前累计块数, 之前累计段数, 段数}。
 *   file_reader_seek 按目标块二分定位到所在分片，只从该片开始流式取段（不再从链首逐片走）。
 *   键 = (head 簇, map_epoch)；任何 map 块写（file_map_cache_invalidate）、释放/清空整表作废。
 *   链长 >64 片或结构不自洽 ⇒ overflow（不建目录，调用方退回从链首走；绝不给错定位）。
 * ========================================================================== */
#define FILE_MAP_DIR_CHAINS 8u
#define FILE_MAP_DIR_SHARDS 64u
typedef struct file_map_dir_ent {
    stfs_cluster_t blk;
    uint64_t       block_before;
    uint32_t       runs_before;
    uint32_t       n;
} file_map_dir_ent_t;
typedef struct file_map_dir_chain {
    stfs_cluster_t head;
    uint64_t       epoch;
    uint64_t       lru;
    uint32_t       shard_count;
    uint32_t       valid;
    uint32_t       overflow;
    uint32_t       pad0;
    file_map_dir_ent_t ent[FILE_MAP_DIR_SHARDS];
} file_map_dir_chain_t;
STFS_STATIC_ASSERT(sizeof(file_map_dir_chain_t) * FILE_MAP_DIR_CHAINS <= 12608u,
                   "file_map_dir 私有区必须装得下 8 条链 × 64 分片目录");

static file_map_dir_chain_t *file_map_dir_tbl(stfs_meta_context_t *ctx)
{
    return (file_map_dir_chain_t *)(void *)stfs_meta_ctx_i(ctx)->file_map_dir;
}

static void file_map_dir_invalidate_all(stfs_meta_context_t *ctx)
{
    file_map_dir_chain_t *t;
    uint32_t i;

    if (ctx == NULL) { return; }
    t = file_map_dir_tbl(ctx);
    for (i = 0u; i < FILE_MAP_DIR_CHAINS; i++) {
        t[i].valid = 0u;
        t[i].overflow = 0u;
        t[i].shard_count = 0u;
    }
}

/* 写映射块的路径在写前/写后把该簇的旧缓存条目作废（新簇通常本就 miss；belt）。
 * task-17①b：任何 map 块写都可能改变链上某片的 next/内容 ⇒ 分片目录缓存整表作废
 * （map 写相对读很少；作废成本是 8×24B 的 valid 清位）。 */
static void file_map_cache_invalidate(stfs_meta_context_t *ctx, stfs_cluster_t map_blk)
{
    file_map_cache_ent_t *tbl;
    uint32_t i;

    if (ctx == NULL) { return; }
    tbl = file_map_cache_tbl(ctx);
    for (i = 0u; i < FILE_MAP_CACHE_SLOTS; i++) {
        if (tbl[i].valid != 0u && tbl[i].blk == map_blk) { tbl[i].valid = 0u; }
    }
    file_map_dir_invalidate_all(ctx);
}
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
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (file_map_shard_read_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_map_shard_read_impl(ctx, map_blk, sh, ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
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
    const uint8_t *pl = NULL;   /* 非 NULL ⇒ 整簇载荷已在手（一次读），三处解析都从这里取 */

    memset(sh, 0, sizeof(*sh));
    if (map_blk == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->payload_bytes <= STFS_META_FILE_BLOCKHEAD_BYTES) {
        STFS_RET_CORRUPT();               /* 簇装不下块头 ⇒ 本布局不成立 */
    }
    {
        file_map_cache_ent_t *ce = file_map_cache_lookup(ctx, map_blk);

        if (ce != NULL) {
            *sh = ce->sh;                 /* 已校验的整片（含 trailer/next/runs_before） */
            stfs_meta_dbg_mapshard_hit++;
            return STFS_OK;
        }
    }
    stfs_meta_dbg_mapshard_rd++;
    /*
     * ★2026-12-14（task-86）：**映射块三读合一**。
     *   原来：块头(16 B) / NRUN(≤1544 B) / trailer(32 B) 各发一次 `file_block_io` ⇒ **同一个簇读三遍**。
     *   为什么一次读就够：30 层每一次读都是"整簇读进 cluster_scratch + 整簇 CRC32C 校验"
     *   （storage.c:1055 / :1066），簇内部分读只是从那块整簇缓冲里 `memcpy`（storage.c:1482）
     *   ⇒ 三次读读的是**同一份整簇字节**、验的是**同一个 CRC**。所以"一次整载荷读 + 三次内存解析"
     *   读到的字节、验的 CRC、判的错**完全相同**，设备读从 3 次降到 1 次。
     *   闸门：io_scratch 存在且装得下整载荷才走；否则**逐字旧行为**（三次读）。
     *   复用前提（为什么不会踩到批读/批写的 staging）：本函数只在映射装载里被调
     *   （映射读统一走流式游标 `file_map_stream_*` / `file_map_iter_next` → `file_map_shard_read`；
     *    `file_map_validate` 同走流式），而那些调用点
     *   要么在批读挂 bbuf **之前**（file.c:5672 之后才挂）、要么在批写填 staging 的循环之外，
     *   批读/批写循环体内都不回调本函数。
     *   ★2026-12-14（A 档 · 拷贝侧合并写）：这条不变式**多了一个被保护者** —— 写路径的块循环
     *   现在也把 io_scratch 切两段（datas = +0、staging = +n*stride，见 `file_chain_write_impl`
     *   块循环里 A 档那段注释）。闸门本身不用改（本函数只要「装得下整载荷」），但「循环体内
     *   不回调本函数」从**批读/批写**扩成**批读/批写/旧内容合并写**三者：谁在那三个循环里
     *   加一次映射读，就会把 datas 段当整簇解析缓冲用（静默写坏别人的字节）。
     */
    if (ctx->io_scratch != NULL && ctx->io_scratch_bytes >= ctx->payload_bytes &&
        ctx->payload_bytes >= FILE_MAP_TRAILER_BYTES) {
        rc = file_block_io(ctx, map_blk, 0u, ctx->payload_bytes, ctx->io_scratch, NULL,
                           (uint32_t)STFS_VERIFY_CRC32C);
        if (rc != STFS_OK) {
            return rc;
        }
        pl = ctx->io_scratch;
    }
    if (pl != NULL) {
        rc = file_blockhead_get(pl, FILE_BH_V2, NULL, &used, &flags);
    } else {
        rc = file_block_read_hdr(ctx, map_blk, FILE_BH_V2, NULL, &used, &flags);
    }
    if (rc != STFS_OK) {
        return rc;
    }
    if ((flags & STFS_META_FILE_BLOCK_FLAG_LAST) == 0u || used < 8u ||
        used > (uint32_t)sizeof(ws->buf) ||
        used > ctx->payload_bytes - STFS_META_FILE_BLOCKHEAD_BYTES) {
        STFS_RET_CORRUPT();
    }
    if (pl != NULL) {
        memcpy(ws->buf, pl + (size_t)STFS_META_FILE_BLOCKHEAD_BYTES, (size_t)used);
        rc = STFS_OK;
    } else {
        rc = file_block_io(ctx, map_blk, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, used, ws->buf, NULL,
                           (uint32_t)STFS_VERIFY_CRC32C);
    }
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
    if (pl != NULL) {
        /* trailer 位置固定 = 载荷末端 32 B（FILE_MAP_TRAILER_BYTES），已在整载荷里 ⇒ 只解析。 */
        file_map_trailer_get(pl + (size_t)ctx->payload_bytes - (size_t)FILE_MAP_TRAILER_BYTES,
                             &sh->trailer_has, &sh->flags, &sh->next_blk, &sh->shard_index,
                             &sh->runs_before, &sh->reserved);
        rc = STFS_OK;
    } else {
        rc = file_map_trailer_load(ctx, map_blk, &sh->trailer_has, &sh->flags, &sh->next_blk,
                                   &sh->shard_index, &sh->runs_before, &sh->reserved);
    }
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
    file_map_cache_store(ctx, map_blk, sh);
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
/* ★2026-12-03 只读取证：数"读了多少个映射块"。
 *   为什么必须有它：③d 的读量一直只有总数，无法判断"映射链装载"占了多少。
 *   本文件是 freestanding（无 stdio），所以只累加；打印交给宿主工具 stfs_use。 */
unsigned long long g_stfs_dbg_map_blocks = 0ull;
unsigned long long g_stfs_dbg_cw_before = 0ull;
unsigned long long g_stfs_dbg_cw_reads = 0ull;
unsigned long long g_stfs_dbg_fastwin_reads = 0ull;
unsigned long long g_stfs_dbg_relay_reads = 0ull;
unsigned long long g_stfs_dbg_fast_before = 0ull;
unsigned long long g_stfs_dbg_wr_before = 0ull;
unsigned long long g_stfs_dbg_wr_bytes_before = 0ull;
unsigned long long g_stfs_dbg_batch_seq = 0ull;
unsigned long long g_stfs_dbg_rr_calls = 0ull;
unsigned long long g_stfs_dbg_win[64][4];
unsigned long long g_stfs_dbg_rr_win = 0ull;
unsigned long long g_stfs_dbg_fr_calls = 0ull;
unsigned long long g_stfs_dbg_fx_rcl = 0ull;

unsigned long long g_stfs_dbg_fr_bytes = 0ull;
unsigned long long g_stfs_dbg_rr_fb = 0ull;
unsigned int g_stfs_dbg_win_n = 0u;
unsigned long long g_stfs_dbg_rr_bytes = 0ull;
unsigned long long g_stfs_dbg_batch_reads[256];
unsigned long long g_stfs_dbg_batch_bytes[256];
unsigned int g_stfs_dbg_batch_n = 0u;

/* task-17①b：建/查逻辑块→分片目录缓存。返回 OK 表示建筑/命中（可能 overflow=1 表示不建目录）；
 * 结构异常原样返回错误（调用方退回原流式走查时仍会被抓到）。 */
static stfs_status_t file_map_dir_build(stfs_meta_context_t *ctx, stfs_cluster_t head,
                                       uint64_t block_count, file_map_dir_chain_t **out_chain)
{
    stfs_meta_ctx_internal_t *ci = stfs_meta_ctx_i(ctx);
    file_map_dir_chain_t *tbl = file_map_dir_tbl(ctx);
    stfs_cluster_t cur;
    uint64_t block_before = 0u;
    uint64_t runs_before = 0u;
    uint32_t idx = 0u;
    uint32_t i, victim = 0u;
    uint64_t oldest = 0u;
    stfs_status_t rc;

    if (out_chain != NULL) { *out_chain = NULL; }
    if (ctx == NULL || head == 0u || block_count == 0u) { return STFS_OK; }
    for (i = 0u; i < FILE_MAP_DIR_CHAINS; i++) {
        if (tbl[i].head == head && tbl[i].epoch == ci->map_epoch && tbl[i].valid != 0u) {
            tbl[i].lru = file_map_clock_tick(ctx);
            if (out_chain != NULL) { *out_chain = &tbl[i]; }
            stfs_meta_dbg_mapdir_hit++;
            return STFS_OK;
        }
    }
    for (i = 0u; i < FILE_MAP_DIR_CHAINS; i++) {
        if (tbl[i].head == head && tbl[i].epoch == ci->map_epoch && tbl[i].overflow != 0u) {
            return STFS_OK;   /* 链太长/不自洽：不反复重试，退回链首走查 */
        }
    }
    /* 选槽：空 / 旧 epoch / LRU 最旧 */
    oldest = UINT64_MAX;
    for (i = 0u; i < FILE_MAP_DIR_CHAINS; i++) {
        if (tbl[i].valid == 0u && tbl[i].overflow == 0u) { victim = i; oldest = 0u; break; }
        if (tbl[i].epoch != ci->map_epoch && tbl[i].valid == 0u && tbl[i].overflow == 0u) { victim = i; oldest = 0u; break; }
        if (tbl[i].lru < oldest) { oldest = tbl[i].lru; victim = i; }
    }
    memset(&tbl[victim], 0, sizeof(tbl[victim]));
    tbl[victim].head = head;
    tbl[victim].epoch = ci->map_epoch;
    stfs_meta_dbg_mapdir_build++;
    {
        uint32_t mark = ci->work_used;
        file_map_shard_t *sh = (file_map_shard_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*sh));

        if (sh == NULL) { tbl[victim].overflow = 1u; return STFS_OK; }
        cur = head;
        while (cur != 0u) {
            memset(sh, 0, sizeof(*sh));
            rc = file_map_shard_read(ctx, cur, sh);
            if (rc != STFS_OK) {
                ci->work_used = mark;
                tbl[victim].overflow = 1u;
                return rc;   /* 原错误上浮（退回走查会再次命中同一错） */
            }
            if (idx >= FILE_MAP_DIR_SHARDS) {
                ci->work_used = mark;
                tbl[victim].overflow = 1u;
                return STFS_OK;   /* >64 片：不建目录 */
            }
            if ((uint32_t)sh->shard_index != idx || (uint64_t)sh->runs_before != runs_before) {
                ci->work_used = mark;
                tbl[victim].overflow = 1u;
                return STFS_OK;   /* 结构不自洽：交给原走查判 CORRUPT */
            }
            tbl[victim].ent[idx].blk = cur;
            tbl[victim].ent[idx].block_before = block_before;
            tbl[victim].ent[idx].runs_before = (uint32_t)runs_before;
            tbl[victim].ent[idx].n = sh->n;
            for (i = 0u; i < sh->n; i++) { block_before += (uint64_t)sh->len[i]; }
            runs_before += (uint64_t)sh->n;
            cur = sh->next_blk;
            idx += 1u;
        }
        ci->work_used = mark;
    }
    if (idx == 0u || block_before != block_count) {
        tbl[victim].overflow = 1u;   /* Σlen 与 block_count 不一致：交给原走查判 CORRUPT */
        return STFS_OK;
    }
    tbl[victim].shard_count = idx;
    tbl[victim].valid = 1u;
    tbl[victim].lru = file_map_clock_tick(ctx);
    if (out_chain != NULL) { *out_chain = &tbl[victim]; }
    return STFS_OK;
}

/* 定位 target_block 所在分片。返回 1 = 命中目录；0 = 无目录/越界（调用方从链首走）。 */
static uint32_t file_map_dir_locate(stfs_meta_context_t *ctx, stfs_cluster_t head,
                                    uint64_t block_count, uint64_t target_block,
                                    stfs_cluster_t *out_blk, uint32_t *out_idx,
                                    uint64_t *out_runs_before, uint64_t *out_block_before)
{
    file_map_dir_chain_t *c = NULL;
    uint32_t lo = 0u, hi, mid = 0u, found = 0u;
    stfs_status_t rc;

    if (ctx == NULL || head == 0u || target_block >= block_count) { return 0u; }
    rc = file_map_dir_build(ctx, head, block_count, &c);
    if (rc != STFS_OK || c == NULL || c->valid == 0u || c->shard_count == 0u) { return 0u; }
    hi = c->shard_count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2u;
        if (c->ent[mid].block_before <= target_block) {
            found = mid;
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    /* 确认 target 落在该片的块范围内（[block_before, next.block_before) / 链尾 = block_count） */
    if (found + 1u < c->shard_count) {
        if (target_block >= c->ent[found + 1u].block_before) { return 0u; }
    }
    if (out_blk != NULL) { *out_blk = c->ent[found].blk; }
    if (out_idx != NULL) { *out_idx = found; }
    if (out_runs_before != NULL) { *out_runs_before = (uint64_t)c->ent[found].runs_before; }
    if (out_block_before != NULL) { *out_block_before = c->ent[found].block_before; }
    if (found != 0u) { stfs_meta_dbg_mapdir_skipped += (unsigned long long)found; }
    return 1u;
}

/* 从目标块所在分片开始初始化迭代游标（跳过分片链前缀；判据 C/D/E 仍由 iter_next 逐片继续校验）。 */
static void file_map_iter_init_seek(file_map_iter_t *it, stfs_meta_context_t *ctx,
                                    stfs_cluster_t map_blk, uint64_t block_count,
                                    uint64_t target_block, uint64_t *out_block_before)
{
    file_map_iter_init(it, ctx, map_blk, block_count);
    if (out_block_before != NULL) { *out_block_before = 0u; }
    if (map_blk == 0u || block_count == 0u || target_block == 0u) { return; }
    {
        stfs_cluster_t blk = 0u;
        uint32_t idx = 0u;
        uint64_t rb = 0u, bb = 0u;

        if (file_map_dir_locate(ctx, map_blk, block_count, target_block, &blk, &idx, &rb, &bb) != 0u) {
            it->next_blk = blk;
            it->shards_seen = idx;
            it->runs_seen = rb;
            it->len_seen = bb;
            if (out_block_before != NULL) { *out_block_before = bb; }
        }
    }
}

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
    g_stfs_dbg_map_blocks++;                   /* 只读取证：即将读一个映射块 */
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

/* ==========================================================================
 * 有界内存段表流（file_map_stream_*）：一次只驻留一个分片，逐段吐出。
 *   链遍历仍唯一走 file_map_iter_next（判据 A–F 一条不松）；段数上限 = 盘空间。
 * ========================================================================== */
static void file_map_stream_init(file_map_stream_t *st, stfs_meta_context_t *ctx,
                                 stfs_cluster_t map_blk, uint64_t block_count)
{
    memset(st, 0, sizeof(*st));
    file_map_iter_init(&st->it, ctx, map_blk, block_count);
}

/* task-17①b：从目标块所在分片开始读（目录缓存命中时跳过分片链前缀）。 */
static void file_map_stream_init_seek(file_map_stream_t *st, stfs_meta_context_t *ctx,
                                      stfs_cluster_t map_blk, uint64_t block_count,
                                      uint64_t target_block, uint64_t *out_block_before)
{
    memset(st, 0, sizeof(*st));
    file_map_iter_init_seek(&st->it, ctx, map_blk, block_count, target_block, out_block_before);
}

static stfs_status_t file_map_stream_next(file_map_stream_t *st, stfs_cluster_t *first,
                                          uint32_t *len, uint32_t *has)
{
    stfs_status_t rc;

    *has = 0u;
    if (st == NULL || first == NULL || len == NULL) { return STFS_ERR_INVALID_ARG; }
    if (st->active == 0u || st->idx >= st->sh.n) {
        rc = file_map_iter_next(&st->it, &st->sh, has);
        if (rc != STFS_OK) { return rc; }
        if (*has == 0u) {
            st->active = 0u;
            st->idx = 0u;
            return STFS_OK;
        }
        st->active = 1u;
        st->idx = 0u;
    }
    *first = st->sh.first[st->idx];
    *len = st->sh.len[st->idx];
    st->idx += 1u;
    *has = 1u;
    return STFS_OK;
}

/* 结构判据（整条链）：链 A–F（iterator）+ 首段同头 / 段长非零 / Σ段长==block_count /
 *   ② 相邻段不可再并（洞+洞、数据物理紧邻）/ ⑥ 洞 ⇔ SPARSE 标志同口。
 *   不读盘（除映射分片本身）。st 由调用方给（工作区或已有 reader 游标），不占栈。 */
static stfs_status_t file_map_runs_verify_impl(stfs_meta_context_t *ctx,
                                               const stfs_meta_file_head_t *fh,
                                               file_map_stream_t *st,
                                               uint32_t *out_runs, uint32_t *out_has_hole,
                                               stfs_cluster_t *out_last_first,
                                               uint32_t *out_last_len)
{
    uint64_t total = 0u;
    uint64_t runs = 0u;
    uint32_t has_hole = 0u;
    stfs_cluster_t pf = 0u;
    uint32_t pl = 0u;

    if (ctx == NULL || fh == NULL || st == NULL || fh->map_blk == 0u || fh->block_count == 0u) {
        STFS_RET_CORRUPT();
    }
    file_map_stream_init(st, ctx, fh->map_blk, fh->block_count);
    for (;;) {
        stfs_cluster_t f = 0u;
        uint32_t l = 0u;
        uint32_t has = 0u;
        stfs_status_t rc = file_map_stream_next(st, &f, &l, &has);

        if (rc != STFS_OK) { return rc; }
        if (has == 0u) { break; }
        if (l == 0u) { STFS_RET_CORRUPT(); }
        if (runs == 0u) {
            if (f != fh->first_blk) { STFS_RET_CORRUPT(); }   /* ① 首段同头 */
        } else {
            if (file_run_is_hole(pf) != 0u && file_run_is_hole(f) != 0u) {
                STFS_RET_CORRUPT();                          /* ② 洞+洞未并 */
            }
            if (file_run_is_hole(pf) == 0u && file_run_is_hole(f) == 0u && pf + pl == f) {
                STFS_RET_CORRUPT();                          /* ② 数据物理紧邻未并 */
            }
        }
        if (file_run_is_hole(f) != 0u) { has_hole = 1u; }
        total += (uint64_t)l;
        runs += 1u;
        if (total > (uint64_t)fh->block_count) { STFS_RET_CORRUPT(); }
        pf = f;
        pl = l;
    }
    if (runs == 0u || total != (uint64_t)fh->block_count) {
        STFS_RET_CORRUPT();                                  /* ① Σ段长 == block_count */
    }
    if ((has_hole != 0u) !=
        ((fh->flags & (uint32_t)STFS_META_FILE_FLAG_SPARSE) != 0u)) {
        STFS_RET_CORRUPT();                                  /* ⑥ 洞与 SPARSE 同口 */
    }
    if (out_runs != NULL) { *out_runs = (uint32_t)((runs > 0xffffffffu) ? 0xffffffffu : runs); }
    if (out_has_hole != NULL) { *out_has_hole = has_hole; }
    if (out_last_first != NULL) { *out_last_first = pf; }
    if (out_last_len != NULL) { *out_last_len = pl; }
    return STFS_OK;
}

/* task-17①c-2：旧链校验与 emit 同趟的唯一实现。
 * 调用方只用一个 file_map_stream_next 循环：每取出旧段前先由本函数补齐全链判据
 * （首段同头 / 相邻不可再并 / 洞⇔SPARSE / Σ段长==block_count），随后立即把该段
 * 放进新映射发射器。任何旧图损坏都在提交前返回 CORRUPT，调用方 abort 归还已写
 * 新分片/批与新数据段（旧头/旧映射/旧数据均未改动）。 */
static void file_map_emit_old_scan_init(file_map_emit_t *em, const stfs_meta_file_head_t *fh,
                                        file_map_stream_t *st)
{
    em->old_fh = fh;
    em->old_total = 0u;
    em->old_runs = 0u;
    em->old_pf = 0u;
    em->old_pl = 0u;
    em->old_has_hole = 0u;
    em->old_done = 0u;
    file_map_stream_init(st, em->ctx, fh->map_blk, fh->block_count);
}

static stfs_status_t file_map_emit_old_scan_next(file_map_emit_t *em, file_map_stream_t *st,
                                                 stfs_cluster_t *out_first, uint32_t *out_len,
                                                 uint32_t *out_has)
{
    stfs_status_t rc;
    stfs_cluster_t f = 0u;
    uint32_t l = 0u;
    uint32_t has = 0u;

    *out_has = 0u;
    if (em->old_fh == NULL || em->old_fh->map_blk == 0u || em->old_fh->block_count == 0u) {
        STFS_RET_CORRUPT();
    }
    if (em->old_done != 0u) { return STFS_OK; }
    rc = file_map_stream_next(st, &f, &l, &has);
    if (rc != STFS_OK) { return rc; }
    if (has == 0u) {
        /* 判据 ①/E/⑥ 的整链收口：与 file_map_runs_verify_impl 逐条同口径。 */
        if (em->old_runs == 0u || em->old_total != (uint64_t)em->old_fh->block_count) {
            STFS_RET_CORRUPT();
        }
        if ((em->old_has_hole != 0u) !=
            ((em->old_fh->flags & (uint32_t)STFS_META_FILE_FLAG_SPARSE) != 0u)) {
            STFS_RET_CORRUPT();
        }
        em->old_done = 1u;
        return STFS_OK;
    }
    if (l == 0u) { STFS_RET_CORRUPT(); }
    if (em->old_runs == 0u) {
        if (f != em->old_fh->first_blk) { STFS_RET_CORRUPT(); }  /* ① 首段同头 */
    } else {
        if (file_run_is_hole(em->old_pf) != 0u && file_run_is_hole(f) != 0u) {
            STFS_RET_CORRUPT();                                  /* ② 洞+洞未并 */
        }
        if (file_run_is_hole(em->old_pf) == 0u && file_run_is_hole(f) == 0u &&
            em->old_pf + em->old_pl == f) {
            STFS_RET_CORRUPT();                                  /* ② 数据物理紧邻未并 */
        }
    }
    if (file_run_is_hole(f) != 0u) { em->old_has_hole = 1u; }
    em->old_total += (uint64_t)l;
    if (em->old_total > (uint64_t)em->old_fh->block_count) { STFS_RET_CORRUPT(); }
    em->old_runs += 1u;
    em->old_pf = f;
    em->old_pl = l;
    *out_first = f;
    *out_len = l;
    *out_has = 1u;
    return STFS_OK;
}

static stfs_status_t file_map_runs_verify(stfs_meta_context_t *ctx,
                                          const stfs_meta_file_head_t *fh,
                                          uint32_t *out_runs, uint32_t *out_has_hole)
{
    uint32_t mark = stfs_meta_ctx_i(ctx)->work_used;
    file_map_verify_work_t *ws;
    stfs_status_t rc;

    ws = (file_map_verify_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) { return STFS_ERR_BUFFER_TOO_SMALL; }
    rc = file_map_runs_verify_impl(ctx, fh, &ws->st, out_runs, out_has_hole, NULL, NULL);
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return rc;
}

/* 流式映射校验：语义 = 原 file_map_validate_core（整图/区间同一实现），只是不把段表装进内存数组。 */
static stfs_status_t file_map_validate_stream_impl(stfs_meta_context_t *ctx,
                                                   const stfs_meta_file_head_t *fh,
                                                   file_map_stream_t *st,
                                                   uint32_t check_alloc, uint64_t b0, uint64_t b1,
                                                   uint32_t check_sum, uint64_t size)
{
    uint32_t cap = file_block_cap(ctx);
    uint64_t k = 0u;
    uint64_t total = 0u;
    uint64_t sum = 0u;
    uint64_t runs = 0u;
    uint32_t has_hole = 0u;
    stfs_cluster_t pf = 0u;
    uint32_t pl = 0u;
    stfs_status_t rc;

    if (cap == 0u || ctx == NULL || fh == NULL || st == NULL || fh->map_blk == 0u) {
        STFS_RET_CORRUPT();
    }
    if (b1 <= b0) { b1 = b0 + 1u; }
    if (b1 > (uint64_t)fh->block_count) { b1 = (uint64_t)fh->block_count; }
    file_map_stream_init(st, ctx, fh->map_blk, fh->block_count);
    for (;;) {
        stfs_cluster_t rf = 0u;
        uint32_t rl = 0u;
        uint32_t has = 0u;
        uint32_t j = 0u;

        rc = file_map_stream_next(st, &rf, &rl, &has);
        if (rc != STFS_OK) { return rc; }
        if (has == 0u) { break; }
        if (rl == 0u) { STFS_RET_CORRUPT(); }
        if (runs == 0u) {
            if (rf != fh->first_blk) { STFS_RET_CORRUPT(); }
        } else {
            if (file_run_is_hole(pf) != 0u && file_run_is_hole(rf) != 0u) { STFS_RET_CORRUPT(); }
            if (file_run_is_hole(pf) == 0u && file_run_is_hole(rf) == 0u && pf + pl == rf) {
                STFS_RET_CORRUPT();
            }
        }
        if (file_run_is_hole(rf) != 0u) { has_hole = 1u; }
        total += (uint64_t)rl;
        if (total > (uint64_t)fh->block_count) { STFS_RET_CORRUPT(); }
        runs += 1u;

        if (file_run_is_hole(rf) != 0u) {
            if (check_sum != 0u) {
                uint64_t t;

                for (t = 0u; t < (uint64_t)rl; t++) {
                    if (sum < size) { sum += (uint64_t)cap; }
                    k += 1u;
                }
            } else {
                uint64_t e = k + (uint64_t)rl;

                if (e > b1) { e = b1; }
                k = e;
            }
        } else if (k < b1) {
            uint32_t batch = 0u;

            if (ctx->io_scratch != NULL && ctx->payload_bytes != 0u) {
                /* 30 的批量读要求目的缓冲装得下 take 个**整簇**（n*cluster_bytes；
                 * 读回后原地压成 payload 序列）。用 payload 当除数会高估 take，
                 * 30 返回 BUFFER_TOO_SMALL 白跑一次再退回逐块。 */
                uint32_t clu_bytes = ctx->payload_bytes +
                                     (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
                batch = (uint32_t)(ctx->io_scratch_bytes / clu_bytes);
                if (ctx->io_batch_bytes != 0u && ctx->payload_bytes != 0u) {
                    uint32_t by_budget = ctx->io_batch_bytes / (uint32_t)ctx->payload_bytes;
                    if (by_budget < batch) { batch = by_budget; }
                } else if (batch > 32u) { batch = 32u; }
            }
            while (j < rl && k < b1) {
                stfs_cluster_t cur = rf + j;
                uint32_t used = 0u;
                uint32_t is_last = ((k + 1u) == (uint64_t)fh->block_count) ? 1u : 0u;
                uint32_t take = rl - j;

                if (k + (uint64_t)take > b1) { take = (uint32_t)(b1 - k); }
                if (k < b0) {
                    uint64_t skip = b0 - k;

                    if (skip >= (uint64_t)take) { j += take; k += (uint64_t)take; continue; }
                    j += (uint32_t)skip;
                    k += skip;
                    take -= (uint32_t)skip;
                    continue;
                }
                if (batch != 0u && take > batch) { take = batch; }
                if (take >= 2u && batch != 0u) {
                    uint32_t t;
                    int pre_ok = 1;
                    stfs_st_io_result_t bio;

                    for (t = 0u; t < take; t++) {
                        if (file_cluster_ok(ctx, rf + j + t) == 0u) { pre_ok = 0; break; }
                        if (check_alloc != 0u &&
                            file_cluster_allocated(ctx, rf + j + t) != STFS_OK) { pre_ok = 0; break; }
                    }
                    if (check_sum == 0u && g_file_read_validate_blocks == 0) {
                        if (pre_ok == 0) { STFS_RET_CORRUPT(); }
                        k += take;
                        j += take;
                        continue;
                    }
                    memset(&bio, 0, sizeof(bio));
                    bio.struct_size = (uint32_t)sizeof(bio);
                    if (pre_ok != 0 &&
                        (STFS_DBG_CNTFX(take), stfs_st_read_clusters(ctx->storage_handle, rf + j, take,
                                              ctx->io_scratch, ctx->io_scratch_bytes,
                                              (uint32_t)STFS_VERIFY_CRC32C, &bio) == STFS_OK)) {
                        for (t = 0u; t < take; t++) {
                            uint32_t u2 = 0u;
                            uint32_t last2 = ((k + 1u) == (uint64_t)fh->block_count) ? 1u : 0u;
                            const uint8_t *bh = ctx->io_scratch + (size_t)t * (size_t)ctx->payload_bytes;

                            rc = file_blockhead_get(bh, FILE_BH_V2, NULL, &u2, NULL);
                            if (rc != STFS_OK) { return rc; }
                            if (last2 == 0u && u2 != cap) { STFS_RET_CORRUPT(); }
                            if (check_sum != 0u && sum < size) { sum += (uint64_t)u2; }
                            k += 1u;
                        }
                        j += take;
                        continue;
                    }
                }
                if (file_cluster_ok(ctx, cur) == 0u) { STFS_RET_CORRUPT(); }
                if (check_alloc != 0u) {
                    rc = file_cluster_allocated(ctx, cur);
                    if (rc != STFS_OK) { return rc; }
                }
                rc = file_block_read_hdr(ctx, cur, FILE_BH_V2, NULL, &used, NULL);
                if (rc != STFS_OK) { return rc; }
                if (used > cap) { STFS_RET_CORRUPT(); }
                if (is_last == 0u && used != cap) { STFS_RET_CORRUPT(); }
                if (check_sum != 0u && sum < size) { sum += (uint64_t)used; }
                j += 1u;
                k += 1u;
            }
            k = k + (uint64_t)(rl - j);   /* 处理范围之外的本段其余块（不读盘） */
        } else {
            k += (uint64_t)rl;
        }
        pf = rf;
        pl = rl;
    }
    if (runs == 0u || total != (uint64_t)fh->block_count) { STFS_RET_CORRUPT(); }
    if ((has_hole != 0u) !=
        ((fh->flags & (uint32_t)STFS_META_FILE_FLAG_SPARSE) != 0u)) { STFS_RET_CORRUPT(); }
    if (check_sum != 0u && sum < size) { STFS_RET_CORRUPT(); }
    return STFS_OK;
}

static stfs_status_t file_map_validate_stream(stfs_meta_context_t *ctx,
                                              const stfs_meta_file_head_t *fh,
                                              uint32_t check_alloc, uint64_t b0, uint64_t b1,
                                              uint32_t check_sum, uint64_t size)
{
    uint32_t mark = stfs_meta_ctx_i(ctx)->work_used;
    file_map_verify_work_t *ws;
    stfs_status_t rc;

    ws = (file_map_verify_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) { return STFS_ERR_BUFFER_TOO_SMALL; }
    rc = file_map_validate_stream_impl(ctx, fh, &ws->st, check_alloc, b0, b1, check_sum, size);
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return rc;
}

/* ★2026-12-21（拆 256 段内存墙）：内部流式遍历（ledger 等处用；不把整张段表装进调用方数组）。 */
typedef stfs_status_t (*stfs_meta_file_map_run_fn)(void *user, stfs_cluster_t first, uint32_t len);

typedef stfs_status_t (*stfs_meta_file_map_shard_fn)(void *user, stfs_cluster_t blk);

/* 遍历映射分片链，把**每一个分片块**交给 fn（ledger 占用集重建必须把整条链算作已用；
 * 只报首片会让第二片在重挂载后被分配器当空闲发出去 ⇒ 下一次改写覆盖旧映射）。 */
stfs_status_t stfs_meta_file_map_walk_shards(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                             uint64_t block_count,
                                             stfs_meta_file_map_shard_fn fn, void *user)
{
    uint32_t mark;
    file_map_verify_work_t *ws;
    stfs_status_t rc = STFS_OK;

    if (ctx == NULL || map_blk == 0u || block_count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    mark = stfs_meta_ctx_i(ctx)->work_used;
    ws = (file_map_verify_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    file_map_iter_init(&ws->st.it, ctx, map_blk, block_count);
    for (;;) {
        stfs_cluster_t cur = ws->st.it.next_blk;
        uint32_t has = 0u;

        rc = file_map_iter_next(&ws->st.it, &ws->st.sh, &has);
        if (rc != STFS_OK || has == 0u) { break; }
        if (fn != NULL) {
            rc = fn(user, cur);
            if (rc != STFS_OK) { break; }
        }
    }
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return rc;
}
stfs_status_t stfs_meta_file_map_walk_runs(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                           uint64_t block_count, stfs_meta_file_map_run_fn fn,
                                           void *user)
{
    uint32_t mark;
    file_map_verify_work_t *ws;
    stfs_status_t rc = STFS_OK;

    if (ctx == NULL || map_blk == 0u || block_count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    mark = stfs_meta_ctx_i(ctx)->work_used;
    ws = (file_map_verify_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) { return STFS_ERR_BUFFER_TOO_SMALL; }
    file_map_stream_init(&ws->st, ctx, map_blk, block_count);
    for (;;) {
        stfs_cluster_t rf = 0u;
        uint32_t rl = 0u;
        uint32_t has = 0u;

        rc = file_map_stream_next(&ws->st, &rf, &rl, &has);
        if (rc != STFS_OK || has == 0u) { break; }
        if (fn != NULL) {
            rc = fn(user, rf, rl);
            if (rc != STFS_OK) { break; }
        }
    }
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return rc;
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
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (file_map_load_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_map_load_impl(ctx, map_blk, first, len, out_n, ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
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
 *   而不是只给首片（"只给首片"= 静默截断 ✗）。整链流式遍历的内部面是
 *   `stfs_meta_file_map_walk_runs`（file.c:6292，包内面）；公开面只有本函数这一档。
 */
stfs_status_t stfs_meta_file_map_load(stfs_handle_t volume, stfs_cluster_t map_blk,
                                      stfs_cluster_t *first, uint32_t *len, uint32_t *out_n)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (first == NULL || len == NULL || out_n == NULL || map_blk == 0u) {
        return STFS_ERR_INVALID_ARG;   /* H-18：map_blk==0 也在 guard 前拒绝（无效调用不触发 retire） */
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    return file_map_load(ctx, map_blk, first, len, out_n);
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
    file_map_shard_t *sh;
    uint32_t has = 0u;
    uint32_t mark;
    stfs_status_t rc;

    if (map_blk == 0u || file_cluster_ok(ctx, map_blk) == 0u) {
        return;
    }
    /* H-37：片表（1540 B）不占栈 —— 放 40 工作区（H-27 新增的 release 链在 H-37 崩溃栈上，
     *   原帧 1736 B；同 file_map_release() 的既有做法）。工作区不够 ⇒ 如实只放链首（安全方向）。 */
    mark = stfs_meta_ctx_i(ctx)->work_used;
    sh = (file_map_shard_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*sh));
    if (sh == NULL) {
        if (free_runs != 0u) {
            file_free_old_map_extent(ctx, map_blk, 1u);
        } else {
            file_free_new_extent(ctx, map_blk, 1u);
        }
        return;
    }
    file_map_iter_init(&it, ctx, map_blk, block_count);
    for (;;) {
        stfs_cluster_t cur = it.next_blk;
        uint32_t i;

        rc = file_map_iter_next(&it, sh, &has);
        if (rc != STFS_OK || has == 0u) {
            break;
        }
        if (free_runs != 0u) {
            for (i = 0u; i < sh->n; i++) {
                /*
                 * ★ I4（稀疏）：**洞段不参与释放** —— 它本来就不占簇；拿 `STFS_CLUSTER_NONE`
                 *   当簇号去 free 只会被拒（或更糟：取决于宿主对越界簇号的处置）。
                 *   这里显式跳过，不是"恰好没释放"。
                 */
                if (file_run_is_hole(sh->first[i]) != 0u) {
                    continue;
                }
                file_free_old_extent(ctx, sh->first[i], sh->len[i]);
            }
        }
        if (free_runs != 0u) {
            file_free_old_map_extent(ctx, cur, 1u);
        } else {
            file_free_new_extent(ctx, cur, 1u);
        }
    }
    if (it.shards_seen == 0u) {
        /* 链首位置由文件头给出 ⇒ 可安全释放 */
        if (free_runs != 0u) {
            file_free_old_map_extent(ctx, map_blk, 1u);
        } else {
            file_free_new_extent(ctx, map_blk, 1u);
        }
    }
    stfs_meta_ctx_i(ctx)->work_used = mark;
}

/**
 * ★ A4（2026-12-14 审计）：**归还簇数的唯一记账点 —— 只加「实际放出」，不加「打算放」**。
 *
 * 改前：`stfs_meta_object_release_all_deleted()` 里四处 `released +=` 加的都是**意图**
 *   （`sh->len[i]` / `1u` / `obj_clusters`），而 `stfs_meta_object_release_deleted()` 的
 *   `got` 出参**取了却没用** ⇒ `cooled == 0`（宿主回填 `reusable == 0`，一簇都没放）时
 *   `released` 照样涨 ⇒ `res.clusters_released` / 逐条回收的 `out_clusters` 虚高 ⇒
 *   判据②（请求合并）与 WP5（写放大）拿这个数当"回收了多少簇"的读数时，就是
 *   **数字在涨、实际没放**（不是代码错，是读数骗人 —— 与今晚四扇红门同类）。
 *   实测：5000 B 的文件、宿主回填 reusable == 0 时，改前报 **4** 簇，实际一簇没放。
 *
 * 现在：`got` 是唯一来源，语义由 `cow.c` 钉死 = **真交给分配器**的簇数：
 *   · 冷透且宿主回填 `reusable == 1` ⇒ `clusters`（真放）；
 *   · 没冷透（`reusable == 0`）⇒ **0**（簇留在延迟释放；cow.c 同时把它记进
 *     `stats.orphan_clusters` ⇒ **意图没有消失，只是没变成"已回收"**）；
 *   · 未接线 `release_cooled` 的直落路径 ⇒ `clusters`（cow.c 真的调了 `free_clusters`，
 *     另记 `stats.clusters_freed_uncooled`）。
 *   ⇒ 意图（want）与实际（got）的差额**不需要**在 file.c 再加一个计数器：没放掉的那部分
 *   已经由 cow.c 记在 `stats.orphan_clusters`（可查、可核），两笔账相加即意图总量。
 *   （今天的 Windows 驱动就是"未接线"这一态：若直落路径不回填 `got`，这里会恒报 0 ——
 *   那是反方向的假读数，同样不可接受，故 cow.c 同步补齐。）
 *
 * 宿主回填超过请求量（契约外，不该发生）⇒ **夹到 want**：宁可少报，绝不放大读数。
 */
static uint64_t file_release_deleted_actual(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                            uint32_t want, uint64_t file_id)
{
    uint32_t got = 0u;

    if (stfs_meta_refcount_enabled(ctx) != 0u) {
        uint32_t refs = 1u;

        if (stfs_meta_refcount_release_edge(ctx, cluster, want, &refs) != STFS_OK) {
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += want;
            g_stfs_dbg_orphan_file_other += want;
            return 0u;          /* 记账不一致：不交还（宁可泄漏） */
        }
        if (refs != 0u) {
            return 0u;          /* 快照 / 克隆仍持有：这条边不是最后一个引用 */
        }
        (void)stfs_meta_refc_reap(&stfs_meta_ctx_i(ctx)->refcount, cluster, want);
    }
    if (stfs_meta_object_release_deleted(ctx, cluster, want, file_id, &got) != STFS_OK) {
        return 0u;              /* 失败：一个簇都没放（cow.c 契约：出参不写 / 为 0） */
    }
    return (got > want) ? (uint64_t)want : (uint64_t)got;
}

/**
 * ★ P0（2026-11-12 Lead 实测）：**删除回收要交还整个文件占的簇**，不只是对象头。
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
 * @return **实际放出**的簇数 = 真交给分配器的簇数（各处 `got` 之和）。口径在 2026-12-14
 *         （A4 审计）收紧：改前是"交还成功即计入"，把「没冷透 ⇒ 进 DELAYED」也算进去 ——
 *         那批簇**没有**变成可复用，却让 `clusters_released` / `out_clusters` 涨起来。
 *         现在 DELAYED 不计入（它由 `stats.orphan_clusters` 记账），未接线 release_cooled 的
 *         直落路径照计（`free_clusters` 已返回 OK，簇真的回来了）。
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
        uint32_t mark = stfs_meta_ctx_i(ctx)->work_used;

        /* ★ P1（Lead 2026-11-12，单独成批·第 1 个）：片表 ~1540 B 不占栈（改前帧 2184 B），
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
                /* ★ I4：洞段不占簇 ⇒ 不交还（也不拿 NONE 去调用释放通道） */
                if (file_run_is_hole(sh->first[i]) != 0u) {
                    continue;
                }
                /* 数据游程：只加**实际放出**的簇数（A4；改前加的是 sh->len[i] = 意图）。 */
                released += file_release_deleted_actual(ctx, sh->first[i], sh->len[i], file_id);
            }
            /* 映射分片块自己（A4：同上，加 got 不加 1u）。 */
            released += file_release_deleted_actual(ctx, cur, 1u, file_id);
        }
        if (it.shards_seen == 0u) {
            /* 链首（片表一个都没读出来时，位置由文件头给出）（A4：同上）。 */
            released += file_release_deleted_actual(ctx, fh.map_blk, 1u, file_id);
        }
        stfs_meta_ctx_i(ctx)->work_used = mark;                /* 出口复位（本函数无早退，只有这一处 + 上面 NULL 分支） */
    }
    /* 对象头（最后交还）（A4：同上，加 got 不加 obj_clusters）。 */
    released += file_release_deleted_actual(ctx, obj_cluster, obj_clusters, file_id);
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
    /* H-27：pending 组内旧映射+旧数据整体延到组关闭 D 之后退休。 */
    if (file_cg_defer(ctx, STFS_META_CG_REL_BLOCK_FULL, (uint64_t)map_blk, block_count, 0u, 0u) != 0) {
        return;
    }
    file_map_chain_release(ctx, map_blk, block_count, 1u);
}

/* 只释放旧映射块本身（不释放它描述的数据段）：纯扩/缩快路复用旧数据的映射后，旧映射链
 * 在提交成功后按“旧块”归还，数据簇归新映射继续引用。 */
static void file_map_release_map_only_now(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                          uint64_t block_count)
{
    file_map_iter_t it;
    file_map_shard_t *sh;
    uint32_t has = 0u;
    uint32_t mark;
    stfs_status_t rc;

    if (map_blk == 0u || file_cluster_ok(ctx, map_blk) == 0u) { return; }
    /* H-37：片表不占栈（原帧 1720 B）→ 工作区。 */
    mark = stfs_meta_ctx_i(ctx)->work_used;
    sh = (file_map_shard_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*sh));
    if (sh == NULL) {
        file_free_old_map_extent(ctx, map_blk, 1u);
        return;
    }
    file_map_iter_init(&it, ctx, map_blk, block_count);
    for (;;) {
        stfs_cluster_t cur = it.next_blk;
        rc = file_map_iter_next(&it, sh, &has);
        if (rc != STFS_OK || has == 0u) { break; }
        file_free_old_map_extent(ctx, cur, 1u);
    }
    if (it.shards_seen == 0u) {
        file_free_old_map_extent(ctx, map_blk, 1u);
    }
    stfs_meta_ctx_i(ctx)->work_used = mark;
}

static void file_map_release_map_only(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                      uint64_t block_count)
{
    /* H-27：pending 组内旧映射块延到组关闭 D 之后退休。 */
    if (file_cg_defer(ctx, STFS_META_CG_REL_MAP_ONLY, (uint64_t)map_blk, block_count, 0u, 0u) != 0) {
        return;
    }
    file_map_release_map_only_now(ctx, map_blk, block_count);
}

/* H-27：范围退休（覆写快路 / 截断局部）：先按**尚未释放的旧映射**遍历，释放落入逻辑块区间
 * [b0,b1] 的旧数据段，最后才释放旧映射块自己（顺序：数据 → 映射）。 */
static void file_map_release_range(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                   uint64_t block_count, uint32_t b0, uint32_t b1)
{
    file_map_iter_t it;
    file_map_shard_t *sh;
    uint32_t has = 0u;
    uint64_t base = 0u;
    uint32_t mark;
    stfs_status_t rc;

    if (map_blk == 0u || file_cluster_ok(ctx, map_blk) == 0u) { return; }
    /* H-37：片表不占栈（原帧 1816 B，H-37 崩溃栈实测 1808 B）→ 工作区。
     * 工作区不够 ⇒ 如实只放链首（下界泄漏，绝不瞎猜；同 file_map_release 既有口径）。 */
    mark = stfs_meta_ctx_i(ctx)->work_used;
    sh = (file_map_shard_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*sh));
    if (sh == NULL) {
        file_free_old_map_extent(ctx, map_blk, 1u);
        return;
    }
    file_map_iter_init(&it, ctx, map_blk, block_count);
    for (;;) {
        stfs_cluster_t cur = it.next_blk;
        uint32_t i;

        rc = file_map_iter_next(&it, sh, &has);
        if (rc != STFS_OK || has == 0u) { break; }
        for (i = 0u; i < sh->n; i++) {
            uint64_t s0 = base, s1;
            if (file_run_is_hole(sh->first[i]) != 0u) { base += (uint64_t)sh->len[i]; continue; }
            s1 = base + (uint64_t)sh->len[i];
            if (s1 > (uint64_t)b0 && s0 <= (uint64_t)b1) {
                uint64_t lo = (s0 < (uint64_t)b0) ? (uint64_t)b0 : s0;
                uint64_t hi = ((s1 - 1u) > (uint64_t)b1) ? (uint64_t)b1 : (s1 - 1u);
                if (lo <= hi) {
                    stfs_cluster_t first2 = sh->first[i] + (stfs_cluster_t)(lo - s0);
                    uint32_t cnt = (uint32_t)(hi - lo + 1u);
                    if (file_cluster_ok(ctx, first2) != 0u) {
                        file_free_old_extent(ctx, first2, cnt);
                    }
                }
            }
            base = s1;
        }
        file_free_old_map_extent(ctx, cur, 1u);
    }
    if (it.shards_seen == 0u) {
        file_free_old_map_extent(ctx, map_blk, 1u);
    }
    stfs_meta_ctx_i(ctx)->work_used = mark;
}

/* H-27：组关闭（全部 D 已落盘）后统一执行 file/dir/attr 旧簇退休描述符；仅由 cow_cg_close 调。 */
void stfs_meta_cg_release_exec(stfs_meta_context_t *ctx, const stfs_meta_cg_rel_t *r)
{
    if (ctx == NULL || r == NULL) { return; }
    switch (r->kind) {
    case STFS_META_CG_REL_BLOCK_FULL:
        file_map_chain_release(ctx, (stfs_cluster_t)r->a, r->b, 1u);
        break;
    case STFS_META_CG_REL_BLOCK_RANGE:
        file_map_release_range(ctx, (stfs_cluster_t)r->a, r->b, (uint32_t)r->c, (uint32_t)r->d);
        break;
    case STFS_META_CG_REL_MAP_ONLY:
        file_map_release_map_only_now(ctx, (stfs_cluster_t)r->a, r->b);
        break;
    case STFS_META_CG_REL_MAP3_OLD:
        if (r->b != 0u && file_cluster_ok(ctx, (stfs_cluster_t)r->a) != 0u) {
            file_free_old_extent(ctx, (stfs_cluster_t)r->a, (uint32_t)r->b);
        }
        if (r->d != 0u && file_cluster_ok(ctx, (stfs_cluster_t)r->c) != 0u) {
            file_free_old_map_extent(ctx, (stfs_cluster_t)r->c, (uint32_t)r->d);
        }
        break;
    case STFS_META_CG_REL_ATTR_BLOB:
        (void)stfs_meta_attr_blob_release_ref(ctx, (stfs_cluster_t)r->a, (uint32_t)r->b);
        break;
    case STFS_META_CG_REL_EXTENT_OLD:
        if (r->b != 0u && file_cluster_ok(ctx, (stfs_cluster_t)r->a) != 0u) {
            file_free_old_extent(ctx, (stfs_cluster_t)r->a, (uint32_t)r->b);
        }
        break;
    case STFS_META_CG_REL_UNDO_NEW_EXTENT:
        file_free_new_extent(ctx, (stfs_cluster_t)r->a, (uint32_t)r->b);
        break;
    case STFS_META_CG_REL_UNDO_NEW_MAP:
        file_map_chain_release(ctx, (stfs_cluster_t)r->a, r->b, 0u);
        break;
    case STFS_META_CG_REL_UNDO_NEW_BLOB:
        (void)stfs_meta_object_free(ctx, (stfs_cluster_t)r->a, (uint32_t)r->b);
        break;
    default:
        break;
    }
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
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (file_pack_fill_member_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_pack_fill_member_impl(user, subject, data_len, dst, ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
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
    rc = stfs_meta_subject_read_core(fc->volume, subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, &gen);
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
        /* ★task-245：map3（CHUNK）也是合格源档（收纳进 pack = 旧数据搬到共享包；读走 reader mode 4）。
         *   除 BLOCK/map3 之外（成员档/内联档/空档）仍如实红。 */
        if (fh.map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK || fh.block_kind != 1u) {
            STFS_RET_CORRUPT();  /* 枚举时是 v2 数据档 ⇒ 这里必须仍是（否则会丢内容） */
        }
    }
    rc = file_reader_init_any(ctx, ws->fbuf, got, &fh, (uint64_t)subject->a, (uint64_t)data_len,
                              &ws->rd);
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

/* D2-(b)：写后批量收纳触发面 —— 显式调用，默认不接任何自动路径（file_close 的关闭时收纳保持原样）。
 * 语义 = 卷根 + 当前主体表里每个主体各调一次 stfs_meta_pack_absorb；不改 pack 布局/判据。
 * 调用方典型用法：先普通写（pack_scratch 可暂时为 NULL），写完后装上 pack_scratch 调本函数一次。 */
stfs_status_t stfs_meta_pack_absorb_batch(stfs_handle_t volume, uint8_t *image, uint32_t image_bytes,
                                          uint32_t max_members, uint32_t *out_members)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_status_t rc;
    uint32_t total = 0u;
    uint32_t i;

    if (out_members != NULL) { *out_members = 0u; }
    if (ctx == NULL || image == NULL || image_bytes == 0u) { return STFS_ERR_INVALID_ARG; }
    if (ctx->read_only != 0u) { return STFS_ERR_READ_ONLY; }
    for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
        const stfs_meta_subject_entry_t *drow = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];
        stfs_subject_t subj;
        uint32_t more = 0u;

        if (stfs_meta_dir_row_is_directory(drow) == 0) { continue; }
        subj = drow->subject;
        if (subj.a == 0u && subj.b == 0u) { continue; }
        rc = stfs_meta_pack_absorb(volume, &subj, image, image_bytes, max_members, &more);
        if (rc != STFS_OK) { return rc; }
        total += more;
    }
    if (out_members != NULL) { *out_members = total; }
    return STFS_OK;
}

/* D2-(b)：写后批量收纳触发面配置/观测（默认关；纯内存；不改 pack 语义/布局）。
 * 0 = 关回原逐次关闭收纳；>0 = 满 N 次合格关闭后触发一次全卷 batch（见 file_close）。 */
stfs_status_t stfs_meta_pack_batch_config(stfs_handle_t volume, uint32_t every)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (every != 0u && ctx->read_only != 0u) { return STFS_ERR_READ_ONLY; }
    stfs_meta_ctx_i(ctx)->pack_batch_every = every;
    stfs_meta_ctx_i(ctx)->pack_batch_pending = 0u;
    stfs_meta_ctx_i(ctx)->pack_batch_runs = 0u;
    stfs_meta_ctx_i(ctx)->pack_batch_members = 0u;
    return STFS_OK;
}

stfs_status_t stfs_meta_pack_batch_status(stfs_handle_t volume, uint32_t *out_every,
                                          uint32_t *out_pending, uint32_t *out_runs,
                                          uint32_t *out_members)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (out_every != NULL) { *out_every = stfs_meta_ctx_i(ctx)->pack_batch_every; }
    if (out_pending != NULL) { *out_pending = stfs_meta_ctx_i(ctx)->pack_batch_pending; }
    if (out_runs != NULL) { *out_runs = stfs_meta_ctx_i(ctx)->pack_batch_runs; }
    if (out_members != NULL) { *out_members = stfs_meta_ctx_i(ctx)->pack_batch_members; }
    return STFS_OK;
}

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
    /* H-27：PACK 收纳每成员一笔提交 + 逐成员释放旧映射/旧数据 ⇒ 强制同步 D/E（先关已有 pending 组）。 */
    {
        uint32_t saved_suspend = 0u;
        stfs_status_t brc = file_cg_force_sync_begin(work_ctx, &saved_suspend);
        if (brc != STFS_OK) {
            file_cg_force_sync_end(work_ctx, saved_suspend);
            return brc;
        }
        mark = stfs_meta_ctx_i(work_ctx)->work_used;
        ws = (stfs_meta_pack_absorb_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
        if (ws == NULL) {
            file_cg_force_sync_end(work_ctx, saved_suspend);
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        result = stfs_meta_pack_absorb_impl(volume, dir_subject, image, image_bytes, max_members, out_members, ws);
        stfs_meta_ctx_i(work_ctx)->work_used = mark;
        file_cg_force_sync_end(work_ctx, saved_suspend);
        return result;
    }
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
            if (stfs_meta_attrs_area_get_any(ws->cbuf + dh.attrs_off, dh.attrs_cap,
                                    stfs_meta_attr_stride_for_version(dh.version),
                                    e.attrs_slot, &at) !=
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
            rc = stfs_meta_subject_read_core(volume, &e.subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &gotf,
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
            {
                uint32_t takeable = (file_head_is_v2(&fh) != 0u) ? 1u : 0u;

                /* ★task-245：map3（CHUNK）也可作 pack 成员（源读走 reader mode 4；旧段提交后释放）。 */
                if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK && fh.block_kind == 1u) {
                    takeable = 1u;
                }
#if STFS_FCM_MUT_PACK_REFUSE_CHUNK
                if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) { takeable = 0u; }
#endif
                if (takeable == 0u) {
                    continue;         /* 已是成员档 / 内联档 / 空档 ⇒ 无可收 */
                }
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
        file_cm_info_t        cinfo;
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
        rc = stfs_meta_attrs_area_get_any(ws->cbuf + dh.attrs_off, dh.attrs_cap,
                                   stfs_meta_attr_stride_for_version(dh.version),
                                   ws->cand_slot[i], &at);
        if (rc != STFS_OK) {
            return rc;
        }
        if (at.size_bytes != (uint64_t)ws->cands[i].data_len) {
            return STFS_ERR_TXN_CONFLICT;   /* 尺寸在"枚举 → 换版"之间变了 ⇒ 包里的行会与它不符 */
        }
        /* ② 成员档**现读**：世代必须仍是枚举时那个；换版要用的旧块数也取自它 */
        (void)memset(ws->fbuf, 0, sizeof(ws->fbuf));
        rc = stfs_meta_subject_read_core(volume, &ws->cands[i].subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &gotf,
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
        {
            uint32_t takeable = (file_head_is_v2(&fh) != 0u) ? 1u : 0u;

            if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK && fh.block_kind == 1u) {
                takeable = 1u;    /* ★task-245：map3 也是合格源档 */
            }
            if (takeable == 0u) {
                STFS_RET_CORRUPT();   /* 枚举时是 v2/map3 数据档 ⇒ 这里必须仍是（否则换版会丢内容） */
            }
        }
        (void)memset(&cinfo, 0, sizeof(cinfo));
        if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
            /* 旧 map3 的 data/table 段位置在提交后释放用；表不自洽 ⇒ 换版之前如实红。 */
            rc = file_cm_hdr_load(ctx, fh.map_blk, fh.block_count,
                                  (uint64_t)ws->cands[i].data_len, &cinfo);
            if (rc != STFS_OK) {
                return rc;
            }
        }
        /* ③ 属性记录：成员的数据此后由 pack 承载 ⇒ 不再占独立簇（§16.3 的记账口径） */
        at.alloc_bytes = 0u;
        rc = stfs_meta_attrs_area_put_v1_any(ws->cbuf + dh.attrs_off, dh.attrs_cap,
                                      stfs_meta_attr_stride_for_version(dh.version),
                                      ws->cand_slot[i], &at);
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
        if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
#if !STFS_FCM_MUT_PACK_SKIP_CHUNK_RELEASE
            file_cm_release_old(ctx, fh.map_blk, &cinfo);   /* 旧 map3：先 data 段、后 table 段 */
#endif
        } else {
            file_map_release(ctx, fh.map_blk, (uint64_t)fh.block_count);
        }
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

typedef struct stfs_meta_file_ioctl_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
    stfs_cluster_t run_first[STFS_META_MAP_MAX_RUNS];
    uint32_t run_len[STFS_META_MAP_MAX_RUNS];
    uint8_t map_buf[STFS_META_FILE_MAP_BYTES];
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
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (stfs_meta_file_ioctl_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_file_ioctl_impl(volume, handle, code, in_buf, in_len, out_buf, out_len, ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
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
    /* task-282（卫生）：工作区帧不保证零初始化；读对象前先清空 fbuf，避免短对象时尾字节残留。 */
    (void)memset(ws->fbuf, 0, sizeof(ws->fbuf));
    rc = stfs_meta_subject_read_core(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, &gen);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
    if (rc != STFS_OK) {
        return rc;
    }

    if (code == STFS_META_IOCTL_FILE_EXTENTS) {
        /*
         * **加性扩展（零行为）**：摘要 8 B 之后，容量允许时追加每段的
         *   (start_lba u64, count u32, pad u32) 数组（每段 16 B）；容量不足 ⇒ **只写摘要**。
         */
        #define STFS_EXTENT_SUM_BYTES   8u
        #define STFS_EXTENT_RUN_BYTES  16u
        uint32_t ext_cap = *out_len;   /* 入参容量（出参同一个指针） */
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
            uint32_t vmark = stfs_meta_ctx_i(ctx)->work_used;
            file_map_verify_work_t *vw;

            if (fh.block_kind != 1u) {
                STFS_RET_CORRUPT();       /* v2 却报"无数据" ⇒ 自相矛盾 */
            }
            /* ★2026-12-21（流式）：段数不再受 256 内存墙限制；只用工作区里一个分片游标。 */
            rc = file_map_runs_verify(ctx, &fh, &mn, NULL);
            if (rc != STFS_OK) {
                return rc;
            }
            /* 2026-12-03(判据③d): 布局查询只查结构，不再逐块读全文件。
             *   为什么：布局的正确性只依赖映射结构(首段/段长/不可邻接/Σ==block_count，全是纯内存比较)；
             *   逐块读头是防御性检查，而真正读数据时 file_map_validate_range 与 30 层逐簇 CRC 仍然照跑。
             *   实测：getfile 256 MiB 因这一处多读 65,923 簇(整文件)。 */
            rc = file_map_validate_stream(ctx, &fh, 0u, 0u, 1u, 0u, 0u);
            /*        ↑ size=0：只校验结构；check_alloc=0：结构度量**不查**宿主状态表（见函数头） */
            if (rc != STFS_OK) {
                return rc;
            }
            file_wr_u32(out_buf, mn);
            file_wr_u32(out_buf + 4u, fh.block_count);
            *out_len = STFS_EXTENT_SUM_BYTES;
            if (ext_cap >= STFS_EXTENT_SUM_BYTES + STFS_EXTENT_RUN_BYTES * mn) {
                uint32_t ir2 = 0u;
                stfs_status_t src = STFS_OK;

                vw = (file_map_verify_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*vw));
                if (vw == NULL) {
                    return STFS_ERR_BUFFER_TOO_SMALL;
                }
                file_map_stream_init(&vw->st, ctx, fh.map_blk, (uint64_t)fh.block_count);
                for (;;) {
                    stfs_cluster_t rf = 0u;
                    uint32_t rl = 0u;
                    uint32_t has = 0u;
                    uint64_t lba2 = 0ull;
                    uint8_t *slot2;

                    src = file_map_stream_next(&vw->st, &rf, &rl, &has);
                    if (src != STFS_OK) { break; }
                    if (has == 0u) { break; }
                    if (ir2 >= mn) { break; }
                    slot2 = out_buf + STFS_EXTENT_SUM_BYTES + (size_t)ir2 * STFS_EXTENT_RUN_BYTES;

                    /*
                     * ★ I4（稀疏）：洞段**没有物理区间** ⇒ 该项按「lba = 0、count = 段长」写出。
                     *   lba 0 是本层既有的「无对象」哨兵（与 `file_cluster_ok` 的 0 哨兵同一约定），
                     *   不是"第 0 号簇"。摘要里的 `runs` 含洞段（段数 = 映射段数）——这是**段表**
                     *   的度量；要口径更细的分布去 `extent_query`（那里直接给 HOLE 标志）。
                     */
                    if (file_run_is_hole(rf) != 0u) {
                        file_wr_u64(slot2, 0ull);
                        file_wr_u32(slot2 + 8u, rl);
                        file_wr_u32(slot2 + 12u, 0u);
                        ir2 += 1u;
                        continue;
                    }
                    if (stfs_st_cluster_lba(stfs_st_ctx_of(ctx->storage_handle), rf, &lba2) != STFS_OK) {
                        break;
                    }
                    file_wr_u64(slot2, (stfs_cluster_t)lba2);
                    file_wr_u32(slot2 + 8u, rl);
                    file_wr_u32(slot2 + 12u, 0u);
                    ir2 += 1u;
                }
                stfs_meta_ctx_i(ctx)->work_used = vmark;
                if (src != STFS_OK) { return src; }
                *out_len = STFS_EXTENT_SUM_BYTES + STFS_EXTENT_RUN_BYTES * ir2;
            }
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

/* ==========================================================================
 * ★task-227：map3（v4 压缩映射，`map_version == 3`）读路径
 *
 * 盘上形状（格式实现点 = 本包 chunk_index/chunk_read/chunk_write，见
 *   docs/COMPRESS-FORMAT-V4-PROPOSAL-2026-12-15.md §3.2/§3.3）：文件头
 *   map_blk = CKI4 表首簇（连续簇、字节紧排）、block_count = chunk 数（≥1）、first_blk == 0；
 *   CKI4 头 data_first_cluster / data_clusters 指数据区（连续簇，4088 B 载荷/簇紧排）。
 * 表是流式读的：K=4 时表约文件大小/128，整张装进 128 KiB 工作区会破坏 INV-2 的固定工作区 ⇒
 *   按簇读表、流式算整表 CRC，只把要的 24 B 描述符 + 一条 CIX4 blob（≤24+4*8 B）读上来。
 * 校验与 stfs_cr_open 逐条同形（魔数/版本/页移位/K/entry_bytes/保留位/chunk 数对尺寸/
 *   数据簇数对数据字节/整表 CRC/描述符链/blob 长度）；任一处不符 ⇒ CORRUPT（不降级 raw）。
 * ========================================================================== */
static uint32_t file_cm_crc_update(uint32_t crc, const uint8_t *p, uint32_t n)
{
    uint32_t i;
    uint32_t b;

    for (i = 0u; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (b = 0u; b < 8u; b++) {
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
        }
    }
    return crc;
}

static stfs_status_t file_cm_run_read(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                      uint64_t b_off, uint32_t len, uint8_t *dst)
{
    uint32_t done = 0u;

    if (ctx->payload_bytes == 0u) { return STFS_ERR_NOT_SUPPORTED; }
    while (done < len) {
        uint64_t rel = b_off + (uint64_t)done;
        uint64_t cl = (uint64_t)first + rel / (uint64_t)ctx->payload_bytes;
        uint32_t intra = (uint32_t)(rel % (uint64_t)ctx->payload_bytes);
        uint32_t take = ctx->payload_bytes - intra;
        stfs_status_t rc;

        if (take > len - done) { take = len - done; }
        if (cl >= ctx->storage.cluster_count) { return STFS_CORRUPT_CODE(); }
        rc = file_block_io(ctx, (stfs_cluster_t)cl, intra, take, dst + done, NULL,
                           (uint32_t)STFS_VERIFY_CRC32C);
        if (rc != STFS_OK) { return rc; }
        done += take;
    }
    return STFS_OK;
}

static stfs_status_t file_cm_hdr_load(stfs_meta_context_t *ctx, stfs_cluster_t table_first,
                                      uint32_t block_count, uint64_t file_size,
                                      file_cm_info_t *out)
{
    uint8_t hdr[STFS_CR_TABLE_HEADER_BYTES];
    uint32_t pages;
    uint32_t k;
    uint32_t cc;
    uint32_t dc;
    uint64_t tb;
    uint64_t tc;
    uint64_t expect;
    stfs_status_t rc;

    if (file_size == 0u) { return STFS_CORRUPT_CODE(); }
    if (ctx->payload_bytes != (uint32_t)STFS_CR_CLUSTER_PAYLOAD) { stfs_debug_site = "cmh-payload"; return STFS_ERR_NOT_SUPPORTED; }
    {
        uint64_t p64 = (file_size + (uint64_t)STFS_CR_PAGE_BYTES - 1u) / (uint64_t)STFS_CR_PAGE_BYTES;

        if (p64 > 0x7FFFFFFFull) { return STFS_ERR_NOT_SUPPORTED; }
        pages = (uint32_t)p64;
    }
    rc = file_cm_run_read(ctx, table_first, 0u, (uint32_t)sizeof(hdr), hdr);
    if (rc != STFS_OK) { return rc; }
    stfs_debug_site = "cmh-magic";
    if (hdr[0] != 'C' || hdr[1] != 'K' || hdr[2] != 'I' || hdr[3] != '4') { return STFS_CORRUPT_CODE(); }
    if (hdr[4] != 1u || hdr[5] != 12u) { return STFS_ERR_NOT_SUPPORTED; }
    k = (uint32_t)hdr[6] | ((uint32_t)hdr[7] << 8);
    if (k != 1u && k != 2u && k != 4u && k != 8u) { return STFS_ERR_NOT_SUPPORTED; }
    if (hdr[8] != 4u) { return STFS_ERR_NOT_SUPPORTED; }
    if (hdr[10] != 0u || hdr[11] != 0u) { return STFS_CORRUPT_CODE(); }
    cc = file_rd_u32(hdr + 12u);
    dc = file_rd_u32(hdr + 24u);
    if (cc == 0u || dc == 0u || cc != block_count) { stfs_debug_site = "cmh-cc"; return STFS_CORRUPT_CODE(); }
    expect = ((uint64_t)pages + (uint64_t)k - 1u) / (uint64_t)k;
    if ((uint64_t)cc != expect) { stfs_debug_site = "cmh-expect"; return STFS_CORRUPT_CODE(); }
    out->data_first = file_rd_u64(hdr + 16u);
    if (out->data_first == 0u) { return STFS_CORRUPT_CODE(); }
    /* 表 = CKI4 头(32) + 描述符(24/chunk) + 每个 chunk 的 CIX4 blob(24 头 + 4/页) ⇒ 32 + 48*cc + 4*pages */
    tb = (uint64_t)STFS_CR_TABLE_HEADER_BYTES +
         (uint64_t)cc * ((uint64_t)STFS_CR_DESC_BYTES + (uint64_t)STFS_CI_HEADER_BYTES) +
         (uint64_t)pages * (uint64_t)STFS_CI_ENTRY_BYTES;
    if (tb > 0x7FFFFFFFull) { return STFS_ERR_NOT_SUPPORTED; }
    tc = (tb + (uint64_t)STFS_CR_CLUSTER_PAYLOAD - 1u) / (uint64_t)STFS_CR_CLUSTER_PAYLOAD;
    if ((uint64_t)table_first + tc > ctx->storage.cluster_count ||
        out->data_first + (uint64_t)dc > ctx->storage.cluster_count) { stfs_debug_site = "cmh-range"; return STFS_CORRUPT_CODE(); }
    /* 表区与数据区不得重叠（重叠 = 自相矛盾的头）。 */
    if (!((uint64_t)table_first + tc <= out->data_first) &&
        !(out->data_first + (uint64_t)dc <= (uint64_t)table_first)) { stfs_debug_site = "cmh-overlap"; return STFS_CORRUPT_CODE(); }
    stfs_debug_site = "cmh-ok";
    out->chunk_pages = k;
    out->chunk_count = cc;
    out->page_count = pages;
    out->data_clusters = dc;
    out->table_bytes = (uint32_t)tb;
    out->table_clusters = (uint32_t)tc;
    out->file_size = file_size;
    return STFS_OK;
}


/*
 * ★task-245：map3 文件头引用的两段簇（CKI4 表段 / 数据段）—— ledger walker（快照/COW 克隆的 pin 与
 *   释放、占用集）用的唯一读数点。**不需要文件尺寸**：表段字节数从 CKI4 头 + 各 chunk 描述符的
 *   index_bytes 直接推出（页数就在 blob 长度里：index_bytes = 24 + 4×pages）。
 * 判据（与 file_cm_hdr_load / file_cm_validate 同口径，缺一条即 CORRUPT）：魔数/版本/K/entry_bytes/
 *   保留位、chunk 数 == block_count、data_first!=0、描述符链紧排/stored_bytes>0、index_bytes 对齐且
 *   页数 ≤ K（非末 chunk 恰 K 页）、data_clusters == ceil(Σstored_bytes/4088)、表/数据区越界或重叠。
 */
stfs_status_t stfs_meta_file_chunk_runs(stfs_meta_context_t *ctx, const stfs_meta_file_head_t *fh,
                                        stfs_cluster_t *out_table_first, uint32_t *out_table_clusters,
                                        uint64_t *out_data_first, uint32_t *out_data_clusters)
{
    uint8_t hdr[STFS_CR_TABLE_HEADER_BYTES];
    uint64_t tb;
    uint64_t data_run = 0u;
    uint64_t df;
    uint32_t k;
    uint32_t cc;
    uint32_t dc;
    uint32_t i;
    stfs_status_t rc;

    if (ctx == NULL || fh == NULL || out_table_first == NULL || out_table_clusters == NULL ||
        out_data_first == NULL || out_data_clusters == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (fh->map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK || fh->first_blk != 0u ||
        fh->map_blk == 0u || fh->block_count == 0u) {
        STFS_RET_CORRUPT();
    }
    rc = file_cm_run_read(ctx, fh->map_blk, 0u, (uint32_t)sizeof(hdr), hdr);
    if (rc != STFS_OK) { return rc; }
    if (hdr[0] != 'C' || hdr[1] != 'K' || hdr[2] != 'I' || hdr[3] != '4' ||
        hdr[4] != 1u || hdr[5] != 12u || hdr[8] != 4u || hdr[10] != 0u || hdr[11] != 0u) {
        STFS_RET_CORRUPT();
    }
    k = (uint32_t)hdr[6] | ((uint32_t)hdr[7] << 8);
    if (k != 1u && k != 2u && k != 4u && k != 8u) { STFS_RET_CORRUPT(); }
    cc = file_rd_u32(hdr + 12u);
    df = file_rd_u64(hdr + 16u);
    dc = file_rd_u32(hdr + 24u);
    if (cc == 0u || dc == 0u || cc != fh->block_count || df == 0u) { STFS_RET_CORRUPT(); }
    tb = (uint64_t)STFS_CR_TABLE_HEADER_BYTES + (uint64_t)cc * (uint64_t)STFS_CR_DESC_BYTES;
    for (i = 0u; i < cc; i++) {
        uint8_t d[STFS_CR_DESC_BYTES];
        uint64_t data_off;
        uint32_t stored_bytes;
        uint32_t index_bytes;
        uint32_t flags;
        uint32_t pages;

        rc = file_cm_run_read(ctx, fh->map_blk,
                              (uint64_t)STFS_CR_TABLE_HEADER_BYTES + (uint64_t)i * (uint64_t)STFS_CR_DESC_BYTES,
                              (uint32_t)sizeof(d), d);
        if (rc != STFS_OK) { return rc; }
        data_off = file_rd_u64(d);
        stored_bytes = file_rd_u32(d + 8u);
        index_bytes = file_rd_u32(d + 16u);
        flags = file_rd_u32(d + 20u);
        if (flags != 0u || stored_bytes == 0u || data_off != data_run) { STFS_RET_CORRUPT(); }
        if (index_bytes < (uint32_t)STFS_CI_HEADER_BYTES ||
            ((index_bytes - (uint32_t)STFS_CI_HEADER_BYTES) % (uint32_t)STFS_CI_ENTRY_BYTES) != 0u) {
            STFS_RET_CORRUPT();
        }
        pages = (index_bytes - (uint32_t)STFS_CI_HEADER_BYTES) / (uint32_t)STFS_CI_ENTRY_BYTES;
        if (pages == 0u || pages > k) { STFS_RET_CORRUPT(); }
        if (i + 1u < cc && pages != k) { STFS_RET_CORRUPT(); }   /* 非末 chunk 必满 K 页 */
        tb += (uint64_t)STFS_CI_HEADER_BYTES + (uint64_t)index_bytes;
        data_run += (uint64_t)stored_bytes;
    }
    if (data_run == 0u) { STFS_RET_CORRUPT(); }
    {
        uint64_t tcl = (tb + (uint64_t)STFS_CR_CLUSTER_PAYLOAD - 1u) / (uint64_t)STFS_CR_CLUSTER_PAYLOAD;
        uint64_t dcl = (data_run + (uint64_t)STFS_CR_CLUSTER_PAYLOAD - 1u) /
                       (uint64_t)STFS_CR_CLUSTER_PAYLOAD;

        if (dcl != (uint64_t)dc) { STFS_RET_CORRUPT(); }
        if (tcl == 0u || tcl > 0xFFFFFFFFull || tb > 0x7FFFFFFFull) { STFS_RET_CORRUPT(); }
        if ((uint64_t)fh->map_blk + tcl > (uint64_t)ctx->storage.cluster_count ||
            df + dcl > (uint64_t)ctx->storage.cluster_count) { STFS_RET_CORRUPT(); }
        if (!((uint64_t)fh->map_blk + tcl <= df) && !(df + dcl <= (uint64_t)fh->map_blk)) {
            STFS_RET_CORRUPT();   /* 表区与数据区不得重叠（同 file_cm_hdr_load） */
        }
        *out_table_first = fh->map_blk;
        *out_table_clusters = (uint32_t)tcl;
        *out_data_first = df;
        *out_data_clusters = dc;
    }
    return STFS_OK;
}
static stfs_status_t file_cm_validate(stfs_meta_context_t *ctx, stfs_cluster_t table_first,
                                      uint32_t block_count, uint64_t file_size,
                                      file_cm_info_t *info)
{
    uint8_t seg[256];
    uint8_t crcb[4];
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t want;
    uint64_t off;
    uint32_t i;
    uint64_t data_run;
    uint64_t index_end;
    uint64_t data_cap;
    stfs_status_t rc;

    stfs_debug_site = "cmv-enter";
    rc = file_cm_hdr_load(ctx, table_first, block_count, file_size, info);
    if (rc != STFS_OK) { stfs_debug_site = "cmv-hdr"; return rc; }
    rc = file_cm_run_read(ctx, table_first, 0u, 28u, seg);
    if (rc != STFS_OK) { return rc; }
    crc = file_cm_crc_update(crc, seg, 28u);
    rc = file_cm_run_read(ctx, table_first, 28u, 4u, crcb);
    if (rc != STFS_OK) { return rc; }
    want = file_rd_u32(crcb);
    off = (uint64_t)STFS_CR_TABLE_HEADER_BYTES;
    while (off < (uint64_t)info->table_bytes) {
        uint64_t left = (uint64_t)info->table_bytes - off;
        uint32_t take = (left > (uint64_t)sizeof(seg)) ? (uint32_t)sizeof(seg) : (uint32_t)left;

        rc = file_cm_run_read(ctx, table_first, off, take, seg);
        if (rc != STFS_OK) { return rc; }
        crc = file_cm_crc_update(crc, seg, take);
        off += take;
    }
    stfs_debug_site = "cmv-crc";
    if ((crc ^ 0xFFFFFFFFu) != want) { return STFS_CORRUPT_CODE(); }
    stfs_debug_site = "cmv-crc-ok";
    /* 描述符链（与 stfs_cr_open 逐条同形）：chunk 数据紧排、blob 紧排、长度与页数吻合。 */
    data_run = 0u;
    index_end = (uint64_t)STFS_CR_TABLE_HEADER_BYTES + (uint64_t)info->chunk_count * STFS_CR_DESC_BYTES;
    data_cap = (uint64_t)info->data_clusters * (uint64_t)STFS_CR_CLUSTER_PAYLOAD;
    for (i = 0u; i < info->chunk_count; i++) {
        uint8_t d[STFS_CR_DESC_BYTES];
        uint64_t data_off;
        uint32_t stored_bytes;
        uint32_t index_off;
        uint32_t index_bytes;
        uint32_t flags;
        uint32_t blob_pages;
        uint64_t pages_this;

        rc = file_cm_run_read(ctx, table_first,
                              (uint64_t)STFS_CR_TABLE_HEADER_BYTES + (uint64_t)i * STFS_CR_DESC_BYTES,
                              STFS_CR_DESC_BYTES, d);
        if (rc != STFS_OK) { return rc; }
        data_off = file_rd_u64(d);
        stored_bytes = file_rd_u32(d + 8u);
        index_off = file_rd_u32(d + 12u);
        index_bytes = file_rd_u32(d + 16u);
        flags = file_rd_u32(d + 20u);
        stfs_debug_site = "cmv-desc";
        if (flags != 0u) { return STFS_ERR_NOT_SUPPORTED; }
        pages_this = (i + 1u < info->chunk_count)
                         ? (uint64_t)info->chunk_pages
                         : ((uint64_t)info->page_count - (uint64_t)i * info->chunk_pages);
        if (pages_this == 0u || pages_this > (uint64_t)STFS_CI_MAX_PAGES) { return STFS_CORRUPT_CODE(); }
        blob_pages = (uint32_t)pages_this;
        if (stored_bytes == 0u || data_off != data_run) { stfs_debug_site = "cmv-doff"; return STFS_CORRUPT_CODE(); }
        if (data_off + (uint64_t)stored_bytes > data_cap) { stfs_debug_site = "cmv-dcap"; return STFS_CORRUPT_CODE(); }
        if ((uint64_t)index_off != index_end) { stfs_debug_site = "cmv-dioff"; return STFS_CORRUPT_CODE(); }
        if (index_bytes != STFS_CI_HEADER_BYTES + blob_pages * STFS_CI_ENTRY_BYTES) { stfs_debug_site = "cmv-dilen"; return STFS_CORRUPT_CODE(); }
        if (index_end + (uint64_t)index_bytes > (uint64_t)info->table_bytes) { return STFS_CORRUPT_CODE(); }
        data_run += (uint64_t)stored_bytes;
        index_end += (uint64_t)index_bytes;
    }
    if (index_end != (uint64_t)info->table_bytes) { stfs_debug_site = "cmv-dend"; return STFS_CORRUPT_CODE(); }
    if ((uint64_t)info->data_clusters !=
        (data_run + (uint64_t)STFS_CR_CLUSTER_PAYLOAD - 1u) / (uint64_t)STFS_CR_CLUSTER_PAYLOAD) {
        stfs_debug_site = "cmv-dcl"; return STFS_CORRUPT_CODE();
    }
    stfs_debug_site = "cmv-ok";
    return STFS_OK;
}

static stfs_status_t file_cm_page_decode(stfs_meta_context_t *ctx, stfs_cluster_t table_first,
                                         const file_cm_info_t *info, uint32_t page,
                                         uint8_t *sbuf, uint8_t *pagebuf)
{
    uint8_t d[STFS_CR_DESC_BYTES];
    uint8_t blob[STFS_CI_HEADER_BYTES + STFS_CI_ENTRY_BYTES * STFS_CI_MAX_PAGES];
    stfs_ci_view_t view;
    uint64_t data_off;
    uint32_t stored_bytes;
    uint32_t index_off;
    uint32_t index_bytes;
    uint32_t flags;
    uint32_t chunk = page / info->chunk_pages;
    uint32_t page_in = page % info->chunk_pages;
    uint32_t poff = 0u;
    uint32_t plen = 0u;
    uint32_t praw = 0u;
    uint32_t dec = 0u;
    uint64_t lpage;
    stfs_status_t rc;

    if (chunk >= info->chunk_count || page >= info->page_count) { return STFS_CORRUPT_CODE(); }
    rc = file_cm_run_read(ctx, table_first,
                          (uint64_t)STFS_CR_TABLE_HEADER_BYTES + (uint64_t)chunk * STFS_CR_DESC_BYTES,
                          STFS_CR_DESC_BYTES, d);
    if (rc != STFS_OK) { return rc; }
    data_off = file_rd_u64(d);
    stored_bytes = file_rd_u32(d + 8u);
    index_off = file_rd_u32(d + 12u);
    index_bytes = file_rd_u32(d + 16u);
    flags = file_rd_u32(d + 20u);
    if (flags != 0u) { return STFS_ERR_NOT_SUPPORTED; }
    if (index_bytes == 0u || index_bytes > (uint32_t)sizeof(blob)) { return STFS_CORRUPT_CODE(); }
    rc = file_cm_run_read(ctx, table_first, (uint64_t)index_off, index_bytes, blob);
    if (rc != STFS_OK) { return rc; }
    if (stfs_ci_decode(blob, index_bytes, &view) != STFS_CI_OK) { return STFS_CORRUPT_CODE(); }
    if (stfs_ci_page(&view, page_in, &poff, &plen, &praw) != STFS_CI_OK) { return STFS_CORRUPT_CODE(); }
    if (plen == 0u || plen > (uint32_t)STFS_CI_PAGE_BYTES) { return STFS_CORRUPT_CODE(); }
    if ((uint64_t)poff + (uint64_t)plen > (uint64_t)stored_bytes) { return STFS_CORRUPT_CODE(); }
    lpage = (page + 1u < info->page_count)
                ? (uint64_t)STFS_CI_PAGE_BYTES
                : (info->file_size - (uint64_t)page * (uint64_t)STFS_CI_PAGE_BYTES);
    rc = file_cm_run_read(ctx, (stfs_cluster_t)info->data_first, data_off + (uint64_t)poff, plen, sbuf);
    if (rc != STFS_OK) { return rc; }
    if (praw != 0u) {
        if ((uint64_t)plen != lpage) { return STFS_CORRUPT_CODE(); }
        memcpy(pagebuf, sbuf, plen);
        return STFS_OK;
    }
    if (plen > (uint32_t)STFS_CW_COMPRESSED_PAGE_MAX) { return STFS_CORRUPT_CODE(); }
    if (stfs_lz4_decompress(sbuf, plen, pagebuf, (uint32_t)lpage, &dec) != STFS_LZ4_OK) {
        return STFS_CORRUPT_CODE();
    }
    if (dec != (uint32_t)lpage) { return STFS_CORRUPT_CODE(); }
    return STFS_OK;
}

/**
 * ★task-236a：旧 map3 版本的回收（改写/截断提交成功后的**唯一**入口）。
 *   · 顺序：先数据簇、后 CKI4 表簇自己（与 file_map_chain_release 的"指针更新先于旧块释放"同向）；
 *   · 旧版本回收走 file_free_old_extent（引用计数/快照冻结口径与 BLOCK 的旧版本释放同一入口）；
 *   · 段位置/簇数来自 init 时整表校验过的 file_cm_info（不重读盘 ⇒ 提交后没有第二处失败窗口）。
 */
static void file_cm_release_old(stfs_meta_context_t *ctx, stfs_cluster_t table_first,
                                const file_cm_info_t *info)
{
    /* H-27：pending 组内旧 map3 数据段+表段延到组关闭 D 之后退休。 */
    if (file_cg_defer(ctx, STFS_META_CG_REL_MAP3_OLD, (uint64_t)info->data_first,
                      (uint64_t)info->data_clusters, (uint64_t)table_first,
                      (uint64_t)info->table_clusters) != 0) {
        return;
    }
#if STFS_FCM_MUT_SKIP_OLD_RELEASE
    (void)ctx;
    (void)table_first;
    (void)info;
#else
    if (info->data_clusters != 0u &&
        file_cluster_ok(ctx, (stfs_cluster_t)info->data_first) != 0u) {
        file_free_old_extent(ctx, (stfs_cluster_t)info->data_first, info->data_clusters);
    }
    if (info->table_clusters != 0u && file_cluster_ok(ctx, table_first) != 0u) {
        file_free_old_map_extent(ctx, table_first, info->table_clusters);
    }
#endif
}

/**
 * ★task-236a：map3 的 `extent_query`（**压缩页**语义，新口径，不假装沿用 BLOCK 的一一对应）。
 *
 * 段语义（写进 docs/COMPRESS-MAP3-40-2026-12-20.md §10，调用方不得按旧不变量解释）：
 *   · 每个逻辑页（4096 B；尾页 = size − page×4096）发**一段** `STFS_EXTENT_DATA`：
 *     `file_offset = page×4096`，`byte_length = 逻辑页字节数`（= 4096 或尾页），
 *     `first_cluster = data_first + ⌊(data_off+poff)/4088⌋`（该页存储区间首簇，
 *     `poff/plen` 来自该 chunk 的 CIX4 条目），
 *     `cluster_count = 该页存储区间 [data_off+poff, +plen) 覆盖的簇数`（1..K，页可跨簇）；
 *   · 相邻页可能共享同一簇（写侧只保证字节紧排）⇒ 各段**只描述自己那页的存储字节**，
 *     不保证 `cluster_count × cluster_size == byte_length`（压缩页）也不保证物理段互不重叠；
 *   · 游标/分页/`start_offset`/`max_entries`/到文件尾归 0 与既有 BLOCK 语义一致：页满不切段。
 * 判据：整表先过 file_cm_validate（整表 CRC/描述符链/blob 长度）；页条目/区间越界 ⇒ CORRUPT。
 */
static stfs_status_t file_cm_extent_query(stfs_meta_context_t *ctx, const stfs_meta_file_head_t *fh,
                                          uint64_t size, uint64_t cs,
                                          const stfs_extent_query_options_t *opts,
                                          stfs_extent_query_result_t *out)
{
    file_cm_info_t info;
    stfs_file_extent_t *ents = (stfs_file_extent_t *)opts->entries;
    uint8_t d[STFS_CR_DESC_BYTES];
    uint8_t blob[STFS_CI_HEADER_BYTES + STFS_CI_ENTRY_BYTES * STFS_CI_MAX_PAGES];
    stfs_ci_view_t view;
    uint64_t data_off = 0u;
    uint64_t index_off = 0u;
    uint32_t stored_bytes = 0u;
    uint32_t cached_chunk = 0xFFFFFFFFu;
    uint32_t emitted = 0u;
    uint32_t page;
    stfs_status_t rc;

    (void)cs;
    (void)memset(&info, 0, sizeof(info));
    rc = file_cm_validate(ctx, fh->map_blk, fh->block_count, size, &info);
    if (rc != STFS_OK) { return rc; }
    for (page = 0u; page < info.page_count; page++) {
        uint64_t foff = (uint64_t)page * (uint64_t)STFS_CI_PAGE_BYTES;
        uint64_t lpage = (page + 1u < info.page_count)
                             ? (uint64_t)STFS_CI_PAGE_BYTES
                             : (size - foff);
        uint32_t chunk = page / info.chunk_pages;
        uint32_t page_in = page % info.chunk_pages;
        uint32_t poff = 0u;
        uint32_t plen = 0u;
        uint32_t praw = 0u;
        uint64_t rel;
        uint64_t o_rel;
        uint64_t last_rel;
        uint64_t end_rel;

        if (foff + lpage <= opts->start_offset) { continue; }   /* 整页在起点之前 */
        if (emitted >= opts->max_entries) { break; }           /* 页满：不切页 */
        if (foff >= size) { break; }
        if (chunk != cached_chunk) {
            uint32_t index_bytes;
            uint32_t flags;

            rc = file_cm_run_read(ctx, fh->map_blk,
                                  (uint64_t)STFS_CR_TABLE_HEADER_BYTES +
                                      (uint64_t)chunk * STFS_CR_DESC_BYTES,
                                  STFS_CR_DESC_BYTES, d);
            if (rc != STFS_OK) { return rc; }
            data_off = file_rd_u64(d);
            stored_bytes = file_rd_u32(d + 8u);
            index_off = (uint64_t)file_rd_u32(d + 12u);
            index_bytes = file_rd_u32(d + 16u);
            flags = file_rd_u32(d + 20u);
            if (flags != 0u) { return STFS_ERR_NOT_SUPPORTED; }
            if (index_bytes == 0u || index_bytes > (uint32_t)sizeof(blob)) {
                return STFS_CORRUPT_CODE();
            }
            rc = file_cm_run_read(ctx, fh->map_blk, index_off, index_bytes, blob);
            if (rc != STFS_OK) { return rc; }
            if (stfs_ci_decode(blob, index_bytes, &view) != STFS_CI_OK) {
                return STFS_CORRUPT_CODE();
            }
            cached_chunk = chunk;
        }
        if (stfs_ci_page(&view, page_in, &poff, &plen, &praw) != STFS_CI_OK) {
            return STFS_CORRUPT_CODE();
        }
        if (plen == 0u || plen > (uint32_t)STFS_CI_PAGE_BYTES) { return STFS_CORRUPT_CODE(); }
        if ((uint64_t)poff + (uint64_t)plen > (uint64_t)stored_bytes) {
            return STFS_CORRUPT_CODE();
        }
        rel = data_off + (uint64_t)poff;
        end_rel = rel + (uint64_t)plen;
        if (end_rel > (uint64_t)info.data_clusters * (uint64_t)STFS_CR_CLUSTER_PAYLOAD) {
            return STFS_CORRUPT_CODE();
        }
        o_rel = rel / (uint64_t)STFS_CR_CLUSTER_PAYLOAD;
        last_rel = (end_rel - 1u) / (uint64_t)STFS_CR_CLUSTER_PAYLOAD;
        (void)memset(&ents[emitted], 0, sizeof(ents[emitted]));
        ents[emitted].struct_size = (uint32_t)sizeof(ents[emitted]);
        ents[emitted].flags = (uint32_t)STFS_EXTENT_DATA;
        ents[emitted].file_offset = foff;
        ents[emitted].first_cluster = info.data_first + o_rel;
        ents[emitted].cluster_count = last_rel - o_rel + 1u;
        ents[emitted].byte_length = lpage;
#if STFS_FCM_MUT_EXTENT_CLU_BYTES
        ents[emitted].byte_length = ents[emitted].cluster_count * cs;
#endif
        emitted += 1u;
    }
    out->entry_count = emitted;
    if (emitted == 0u) {
        out->next_offset = 0u;
    } else {
        out->next_offset = ents[emitted - 1u].file_offset + ents[emitted - 1u].byte_length;
        if (out->next_offset >= size) { out->next_offset = 0u; }   /* 到文件尾 ⇒ 走完 */
    }
    return STFS_OK;
}

static stfs_status_t file_cm_read_opts(stfs_meta_context_t *ctx, const stfs_meta_file_head_t *fh,
                                       uint64_t size, const stfs_read_options_t *opts,
                                       uint64_t readable, stfs_read_result_t *out)
{
    file_cm_info_t info;
    uint8_t *sbuf;
    uint8_t *pagebuf;
    uint64_t remaining = readable;
    uint64_t foff = opts->offset;
    uint32_t filled_total = 0u;
    uint32_t i;
    stfs_status_t rc;

    memset(&info, 0, sizeof(info));
    rc = file_cm_validate(ctx, fh->map_blk, fh->block_count, size, &info);
    if (rc != STFS_OK) { return rc; }
    sbuf = (uint8_t *)stfs_meta_work_acquire(ctx, STFS_CI_PAGE_BYTES);
    if (sbuf == NULL) { return STFS_ERR_BUFFER_TOO_SMALL; }
    pagebuf = (uint8_t *)stfs_meta_work_acquire(ctx, STFS_CI_PAGE_BYTES);
    if (pagebuf == NULL) { return STFS_ERR_BUFFER_TOO_SMALL; }
    for (i = 0u; i < opts->segment_count && remaining > 0u; i++) {
        uint64_t want = opts->segments[i].length;
        uint8_t *dst = opts->base + (size_t)opts->segments[i].offset;
        uint64_t done = 0u;

        if (want > remaining) { want = remaining; }
        while (done < want) {
            uint32_t page = (uint32_t)(foff >> 12);
            uint32_t poff = (uint32_t)(foff & 4095u);
            uint64_t lpage;
            uint32_t take;

            if (page >= info.page_count) { return STFS_CORRUPT_CODE(); }
            lpage = (page + 1u < info.page_count)
                        ? (uint64_t)STFS_CI_PAGE_BYTES
                        : (size - (uint64_t)page * (uint64_t)STFS_CI_PAGE_BYTES);
            if ((uint64_t)poff >= lpage) { return STFS_CORRUPT_CODE(); }
            take = (uint32_t)(lpage - poff);
            if ((uint64_t)take > want - done) { take = (uint32_t)(want - done); }
            rc = file_cm_page_decode(ctx, fh->map_blk, &info, page, sbuf, pagebuf);
            if (rc != STFS_OK) { return rc; }
            memcpy(dst + (size_t)done, pagebuf + poff, take);
            foff += take;
            done += take;
            filled_total += take;
        }
        remaining -= done;
    }
    out->bytes_read = (uint64_t)filled_total;
    return STFS_OK;
}

/* ★C-root（2026-12-22）：每打开文件槽的读元数据缓存（从 '每次重读盘' 根治）。
 * 键 = (槽 generation, subject, ctx->ledger.txn_id)；任何元数据提交 bump txn_id 即失效。
 * 缓存 attr 记录/文件头载荷/已验证的 reader（含映射流游标）；读命中跳过 file_attr_load、
 * subject_read、filehead_validate、map_validate 与 reader_init/seek。 */
#define FILE_RD_META_CACHE_SLOTS 16u   /* F1：前 8 槽之外另有 16 个元数据缓存（无 256K 数据窗） */
#define FILE_RD_META_BYTES 6024u
#define FILE_RD_CACHE_BYTES 270592u    /* 元数据 + 256 KiB 自适应顺序读数据窗 */
/* F1：元数据与数据窗拆开——前 8 槽仍有完整 256K dbuf；第 9+ 槽（驱动槽池 1024）按
 *   slot 标识进 16 条 LRU 元数据缓存（attr/fbuf/已验证 reader；跳过重复 attr/filehead/
 *   map validate），数据仍按需从盘读。这样 16+ 并发句柄（源/目的/目录）也能吃到元数据缓存，
 *   而不把 256K 数据窗乘成 1024 份。 */
#define FILE_RD_META_FIELDS \
    uint32_t          valid; \
    uint32_t          rd_valid; \
    uint64_t          txn; \
    uint64_t          epoch;      /* 单调 cache_epoch（组回滚 txn_id 退回时不别名） */ \
    uint64_t          gen; \
    stfs_subject_t    subject; \
    stfs_file_attrs_t at; \
    stfs_meta_file_head_t fh; \
    uint8_t           fbuf[STFS_META_FILE_PAYLOAD_BYTES]; \
    uint32_t          pgot; \
    uint32_t          dbuf_valid; \
    uint64_t          dbuf_off; \
    uint32_t          dbuf_len; \
    uint32_t          dbuf_pad; \
    /* R2 写后 patch（store-forwarding）：等长覆盖成功后只保留 dbuf 字节并记 patch 标签； \
     * 下次读仍重建元数据（attr/filehead/map validate），命中则直接内存交付不重读数据。 */ \
    uint32_t          dbuf_patch_valid; \
    uint32_t          dbuf_patch_block;   /* 1 = 写前 map_version==BLOCK */ \
    uint64_t          dbuf_patch_txn; \
    uint64_t          dbuf_patch_epoch; \
    uint64_t          dbuf_patch_size; \
    uint64_t          dbuf_patch_gen; \
    stfs_subject_t    dbuf_patch_subject; \
    /* R2 detector：顺序（含 reorder 4KiB）/步长/区域；决定下一次填窗 64→128→256K。 */ \
    uint32_t          det_have; \
    uint32_t          det_seq_run; \
    uint32_t          det_stride_run; \
    uint32_t          det_region_hits; \
    uint64_t          det_last_off; \
    uint64_t          det_last_end; \
    uint64_t          det_stride; \
    uint64_t          det_region_base; \
    stfs_subject_t    det_subject; \
    file_reader_t     rd;
typedef struct file_rd_meta {
    FILE_RD_META_FIELDS
} file_rd_meta_t;
typedef struct file_rd_cache {
    file_rd_meta_t    m;
    uint8_t           dbuf[262144];
} file_rd_cache_t;
STFS_STATIC_ASSERT(sizeof(file_rd_meta_t) == FILE_RD_META_BYTES,
                   "file_rd_meta_t 必须恰为 6024 B（meta_internal.h 的定长区依赖它）");
STFS_STATIC_ASSERT(sizeof(file_rd_cache_t) <= FILE_RD_CACHE_BYTES,
                   "file_rd_cache 必须装进 FILE_RD_CACHE_BYTES（270592 B）");

static uint64_t file_rd_slot_idx(stfs_meta_context_t *ctx,
                                 const stfs_meta_handle_slot_t *slot)
{
    uintptr_t base, cur;

    if (ctx == NULL || slot == NULL || ctx->handle_slots == NULL) { return UINT64_MAX; }
    base = (uintptr_t)ctx->handle_slots;
    cur = (uintptr_t)slot;
    if (cur < base) { return UINT64_MAX; }
    if ((cur - base) % sizeof(stfs_meta_handle_slot_t) != 0u) { return UINT64_MAX; }
    if ((uint64_t)((cur - base) / sizeof(stfs_meta_handle_slot_t)) >= (uint64_t)ctx->handle_capacity) {
        return UINT64_MAX;
    }
    return (uint64_t)((cur - base) / sizeof(stfs_meta_handle_slot_t));
}

/* 槽的元数据缓存：前 8 槽固定在 file_rd_cache（带 256K dbuf）；其余槽按 (slot,generation)
 *   映射到 file_rd_meta 的 16 条 LRU（无 dbuf）。 */
static file_rd_meta_t *file_rd_cache_get(stfs_meta_context_t *ctx,
                                         const stfs_meta_handle_slot_t *slot)
{
    uint64_t idx;
    stfs_meta_ctx_internal_t *ci;
    uint32_t k, victim = 0u, free_k = 0xFFFFFFFFu;
    uint32_t oldest = 0xFFFFFFFFu;

    if (ctx == NULL || slot == NULL || ctx->handle_slots == NULL) { return NULL; }
    idx = file_rd_slot_idx(ctx, slot);
    if (idx == UINT64_MAX) { return NULL; }
    ci = stfs_meta_ctx_i(ctx);
    if (idx < (uint64_t)STFS_META_SLOT_MAX) {
        return &((file_rd_cache_t *)(void *)(ci->file_rd_cache + (size_t)idx * (size_t)FILE_RD_CACHE_BYTES))->m;
    }
    for (k = 0u; k < FILE_RD_META_CACHE_SLOTS; k++) {
        if (ci->file_rd_meta_owner_slot[k] == (uint32_t)idx &&
            ci->file_rd_meta_owner_gen[k] == slot->generation) {
            ci->file_rd_meta_clock += 1u;
            ci->file_rd_meta_lru[k] = ci->file_rd_meta_clock;
            return (file_rd_meta_t *)(void *)(ci->file_rd_meta + (size_t)k * (size_t)FILE_RD_META_BYTES);
        }
    }
    for (k = 0u; k < FILE_RD_META_CACHE_SLOTS; k++) {
        if (ci->file_rd_meta_owner_gen[k] == 0u) {       /* 未被占用 */
            free_k = k;
            break;
        }
        if (ci->file_rd_meta_owner_slot[k] == (uint32_t)idx) {  /* 同槽旧世代：直接回收 */
            free_k = k;
            break;
        }
        if (ci->file_rd_meta_lru[k] < oldest) {
            oldest = ci->file_rd_meta_lru[k];
            victim = k;
        }
    }
    k = (free_k != 0xFFFFFFFFu) ? free_k : victim;
    memset(ci->file_rd_meta + (size_t)k * (size_t)FILE_RD_META_BYTES, 0, FILE_RD_META_BYTES);
    ci->file_rd_meta_owner_slot[k] = (uint32_t)idx;
    ci->file_rd_meta_owner_gen[k] = slot->generation;
    ci->file_rd_meta_clock += 1u;
    if (ci->file_rd_meta_clock == 0u) { ci->file_rd_meta_clock = 1u; }
    ci->file_rd_meta_lru[k] = ci->file_rd_meta_clock;
    return (file_rd_meta_t *)(void *)(ci->file_rd_meta + (size_t)k * (size_t)FILE_RD_META_BYTES);
}

/* 槽的数据窗（256K）只属于前 8 槽；第 9+ 槽返回 NULL（元数据命中但不缓存数据）。 */
static uint8_t *file_rd_dbuf_of(stfs_meta_context_t *ctx,
                                const stfs_meta_handle_slot_t *slot)
{
    uint64_t idx;
    stfs_meta_ctx_internal_t *ci;

    if (ctx == NULL || slot == NULL || ctx->handle_slots == NULL) { return NULL; }
    idx = file_rd_slot_idx(ctx, slot);
    if (idx == UINT64_MAX || idx >= (uint64_t)STFS_META_SLOT_MAX) { return NULL; }
    ci = stfs_meta_ctx_i(ctx);
    return ((file_rd_cache_t *)(void *)(ci->file_rd_cache + (size_t)idx * (size_t)FILE_RD_CACHE_BYTES))->dbuf;
}

static void file_rd_cache_drop(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot)
{
    file_rd_meta_t *rdc = file_rd_cache_get(ctx, slot);
    if (rdc != NULL) {
        rdc->valid = 0u;
        rdc->rd_valid = 0u;
        rdc->dbuf_valid = 0u;
        rdc->dbuf_patch_valid = 0u;
    }
}
static int file_rd_cache_hit(const file_rd_meta_t *rdc, const stfs_meta_context_t *ctx,
                             const stfs_meta_handle_slot_t *slot)
{
    if (rdc == NULL || slot == NULL || ctx == NULL || rdc->valid == 0u) { return 0; }
    if (rdc->txn != ctx->ledger.txn_id ||
        rdc->epoch != stfs_meta_ctx_i(ctx)->cache_epoch ||
        rdc->gen != slot->generation) { return 0; }
    {
        const uint8_t *a = (const uint8_t *)&rdc->subject;
        const uint8_t *b = (const uint8_t *)&slot->subject;
        uint32_t k;
        for (k = 0u; k < (uint32_t)sizeof(rdc->subject); k++) {
            if (a[k] != b[k]) { return 0; }
        }
    }
    return 1;
}

static int file_rd_subject_eq(const stfs_subject_t *a, const stfs_subject_t *b)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint32_t k;

    if (a == NULL || b == NULL) { return 0; }
    for (k = 0u; k < (uint32_t)sizeof(*a); k++) {
        if (pa[k] != pb[k]) { return 0; }
    }
    return 1;
}

/* R2：顺序/步长/区域 detector（容忍 ±4KiB reorder）。返回本次建议填窗：
 *   顺序连续 >=4/>=8 次、步长稳定 >=3/>=6 次、同区域命中 >=8/>=16 次 ⇒ 64K→128K→256K。
 *   只改「填窗大小」，不改变任何校验/返回语义，也不越过 EOF（调用方按 left 夹紧）。 */
static uint32_t file_rd_det_note(file_rd_meta_t *rdc, const stfs_meta_handle_slot_t *slot,
                                 uint64_t off, uint64_t len)
{
    uint64_t end = off + len;
    uint32_t win = 65536u;

    if (rdc == NULL || slot == NULL) { return win; }
    if (rdc->det_have == 0u || file_rd_subject_eq(&rdc->det_subject, &slot->subject) == 0) {
        memset(&rdc->det_subject, 0, sizeof(rdc->det_subject));
        rdc->det_subject = slot->subject;
        rdc->det_have = 1u;
        rdc->det_seq_run = 0u;
        rdc->det_stride_run = 0u;
        rdc->det_stride = 0u;
        rdc->det_region_hits = 1u;
        rdc->det_region_base = off & ~(uint64_t)65535u;
        rdc->det_last_off = off;
        rdc->det_last_end = end;
        return win;
    }
    if (off > rdc->det_last_off && off + 4096u >= rdc->det_last_end &&
        off <= rdc->det_last_end + 4096u) {
        rdc->det_seq_run += 1u;
    } else {
        rdc->det_seq_run = 0u;
    }
    if (off != rdc->det_last_off) {
        uint64_t stride = (off > rdc->det_last_off) ? (off - rdc->det_last_off)
                                                    : (rdc->det_last_off - off);
        if (rdc->det_stride_run > 0u && stride == rdc->det_stride) {
            rdc->det_stride_run += 1u;
        } else {
            rdc->det_stride = stride;
            rdc->det_stride_run = (stride >= 4096u) ? 1u : 0u;
        }
    }
    if (off >= rdc->det_region_base && off < rdc->det_region_base + 65536u) {
        rdc->det_region_hits += 1u;
    } else {
        rdc->det_region_base = off & ~(uint64_t)65535u;
        rdc->det_region_hits = 1u;
    }
    rdc->det_last_off = off;
    rdc->det_last_end = end;
    if (rdc->det_seq_run >= 4u) { win = 131072u; }
    if (rdc->det_seq_run >= 8u) { win = 262144u; }
    if (rdc->det_stride_run >= 3u && win < 131072u) { win = 131072u; }
    if (rdc->det_stride_run >= 6u) { win = 262144u; }
    if (rdc->det_region_hits >= 8u && win < 131072u) { win = 131072u; }
    if (rdc->det_region_hits >= 16u) { win = 262144u; }
    return win;
}

typedef struct stfs_meta_file_read_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
    file_reader_t rd;
} stfs_meta_file_read_work_t;

/* ==========================================================================
 * task-11 L2b：内容捷径（ZERO/ALIAS）。只在 BLOCK 映射校验/范围检查之后替换数据簇读；
 * ALIAS 只复用仍在 dbuf 中且 hash 再校验一致的源页（不存页副本），源缓存不在 => 走设备读。
 * ========================================================================== */
static const uint8_t *file_find_dbuf_page(stfs_meta_context_t *ctx, uint64_t a, uint64_t b,
                                          uint64_t blk)
{
    uint64_t i;
    uint64_t poff = blk * 4096ull;
    if (ctx == NULL || ctx->handle_slots == NULL) { return NULL; }
    for (i = 0u; i < (uint64_t)ctx->handle_capacity; i++) {
        stfs_meta_handle_slot_t *sl = &ctx->handle_slots[i];
        file_rd_meta_t *rdc;
        uint8_t *db;
        if (sl->kind != STFS_META_SLOT_FILE || sl->subject.a != a || sl->subject.b != b) { continue; }
        rdc = file_rd_cache_get(ctx, sl);
        db = file_rd_dbuf_of(ctx, sl);
        if (rdc == NULL || db == NULL || rdc->dbuf_valid == 0u) { continue; }
        if (rdc->subject.a != a || rdc->subject.b != b) { continue; }
        if (rdc->dbuf_off > poff) { continue; }
        if ((uint64_t)rdc->dbuf_len < (poff - rdc->dbuf_off) + 4096ull) { continue; }
        return db + (size_t)(poff - rdc->dbuf_off);
    }
    return NULL;
}

static void file_content_note_read(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                                   const stfs_read_options_t *opts, const stfs_read_result_t *out)
{
    uint64_t start, end, b0, b1, bi;
    if (ctx == NULL || slot == NULL || opts == NULL || out == NULL || out->bytes_read == 0u) { return; }
    if (opts->segment_count != 1u || opts->segments == NULL || opts->segments[0].offset != 0u) { return; }
    if (opts->base == NULL || opts->bypass_cache != 0u) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_CONTENT) == 0) { return; }
    start = opts->offset;
    end = start + out->bytes_read;
    if (end < start) { return; }
    b0 = (start + 4095ull) >> 12;
    b1 = end >> 12;
    for (bi = b0; bi < b1; bi++) {
        uint64_t boff = bi << 12;
        const uint8_t *p;
        if (boff < start || boff + 4096ull > end) { continue; }
        p = opts->base + (size_t)(boff - start);
        stfs_pred_recent_note(ctx, slot->subject.a, slot->subject.b, bi,
                              stfs_pred_content_hash(p, 4096u));
    }
}

static int file_page_eq_4k(const uint8_t *a, const uint8_t *b)
{
    uint32_t i;
    for (i = 0u; i < 4096u; i++) { if (a[i] != b[i]) { return 0; } }
    return 1;
}

static void file_content_note_write(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                                    uint64_t off, const uint8_t *base, uint32_t len, uint64_t new_size)
{
    uint64_t end, b0, b1, bi;
    if (ctx == NULL || slot == NULL || base == NULL || len == 0u) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_CONTENT) == 0) { return; }
    end = off + (uint64_t)len;
    if (end < off) { return; }
    b0 = (off + 4095ull) >> 12;
    b1 = end >> 12;
    for (bi = b0; bi < b1; bi++) {
        uint64_t boff = bi << 12;
        const uint8_t *p;
        uint32_t k;
        int allzero = 1;
        uint64_t hash, sa = 0u, sb = 0u, sblk = 0u;
        if (boff < off || boff + 4096ull > end) { continue; }
        p = base + (size_t)(boff - off);
        for (k = 0u; k < 4096u; k++) { if (p[k] != 0u) { allzero = 0; break; } }
        if (allzero != 0) {
            stfs_pred_content_put_zero(ctx, &slot->subject, bi, new_size);
            continue;
        }
        hash = stfs_pred_content_hash(p, 4096u);
        if (stfs_pred_recent_find(ctx, hash, &sa, &sb, &sblk) == 0) { continue; }
        if (sa == slot->subject.a && sb == slot->subject.b && sblk == bi) { continue; }
        {
            const uint8_t *src = file_find_dbuf_page(ctx, sa, sb, sblk);
            if (src != NULL && file_page_eq_4k(src, p) != 0) {
                stfs_pred_content_put_alias(ctx, &slot->subject, bi, new_size, sa, sb, sblk, hash);
            }
        }
    }
}

static int file_content_read_shortcut(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                                      const stfs_read_options_t *opts, const stfs_file_attrs_t *at,
                                      const stfs_meta_file_head_t *fh, uint64_t requested,
                                      uint64_t readable, stfs_read_result_t *out)
{
    uint64_t pos, left, seg, seg_pos, last_blk = UINT64_MAX;
    const uint8_t *last_src = NULL;
    int last_zero = 0;
    uint32_t hits_zero = 0u, hits_alias = 0u;
    stfs_meta_ctx_internal_t *ci;
    if (ctx == NULL || slot == NULL || opts == NULL || at == NULL || fh == NULL || out == NULL) { return 0; }
    if (opts->bypass_cache != 0u || requested == 0u || readable < requested) { return 0; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_CONTENT) == 0) { return 0; }
    if (fh->map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK || fh->first_blk == 0u) { return 0; }
    if (opts->offset > UINT64_MAX - requested) { return 0; }
    pos = opts->offset;
    left = requested;
    seg = 0u;
    seg_pos = 0u;
    while (left > 0u) {
        uint64_t take, avail_in_seg;
        uint8_t *dst;
        while (seg < (uint64_t)opts->segment_count && seg_pos >= opts->segments[seg].length) {
            seg += 1u; seg_pos = 0u;
        }
        if (seg >= (uint64_t)opts->segment_count) { return 0; }
        avail_in_seg = opts->segments[seg].length - seg_pos;
        take = (left < avail_in_seg) ? left : avail_in_seg;
        dst = opts->base + (size_t)opts->segments[seg].offset + (size_t)seg_pos;
        while (take > 0u) {
            uint64_t blk = pos >> 12;
            uint32_t int_off = (uint32_t)(pos & 4095u);
            uint64_t piece = 4096u - (uint64_t)int_off;
            if (piece > take) { piece = take; }
            if (blk != last_blk) {
                stfs_app_content_ent_t ent;
                if (stfs_pred_content_lookup(ctx, &slot->subject, blk, &ent) == 0) { return 0; }
                /* P1：条目记录的文件尺寸必须与当前 attr 尺寸一致（写/截断已失效；防直接事务改对象/重用） */
                if (ent.size != at->size_bytes) { return 0; }
                if (ent.kind == STFS_APP_CONTENT_ZERO) {
                    last_zero = 1; last_src = NULL; hits_zero += 1u;
                } else if (ent.kind == STFS_APP_CONTENT_ALIAS) {
                    const uint8_t *src = file_find_dbuf_page(ctx, ent.src_a, ent.src_b, ent.src_blk);
                    if (src == NULL || stfs_pred_content_hash(src, 4096u) != ent.hash) { return 0; }
                    last_zero = 0; last_src = src; hits_alias += 1u;
                } else { return 0; }
                last_blk = blk;
            }
            if (last_zero != 0) { memset(dst, 0, (size_t)piece); }
            else { memcpy(dst, last_src + int_off, (size_t)piece); }
            dst += (size_t)piece;
            pos += piece; left -= piece; take -= piece; seg_pos += piece;
        }
    }
    ci = stfs_meta_ctx_i(ctx);
    if (hits_zero > 0u) {
        ci->pred.zero_hit += (uint64_t)hits_zero;
        stfs_meta_dbg_zero_hit_n += (unsigned long long)hits_zero;
    }
    if (hits_alias > 0u) {
        ci->pred.alias_hit += (uint64_t)hits_alias;
        stfs_meta_dbg_alias_hit_n += (unsigned long long)hits_alias;
    }
    out->bytes_read = requested;
    return 1;
}
/* task-10 P6：next-window prefetch（在需求成功交付后执行；任何错误全部吞掉，不改 out/返回码）。
 * 只用 BLOCK 映射；ahead 由 predict.c 预算/置信/EOF 夹紧给出；stage 写入 2×64KiB 槽。 */
static void file_pred_prefetch_impl(stfs_meta_context_t *ctx,
                                    const stfs_meta_handle_slot_t *slot,
                                    stfs_meta_file_read_work_t *ws,
                                    const stfs_meta_file_head_t *fh,
                                    const uint8_t *fbuf, uint32_t got,
                                    const stfs_pred_decision_t *dec,
                                    const file_rd_meta_t *rdc,
                                    uint64_t file_size, uint64_t off, uint32_t len)
{
    uint32_t stream_idx, ahead, done = 0u, cap, sslot = 0u;
    uint64_t po = 0u, fo;
    uint8_t *sbuf = NULL;
    stfs_status_t rc;

    if (ctx == NULL || slot == NULL || ws == NULL || fh == NULL || fbuf == NULL || dec == NULL) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_STAGE) == 0) { return; }
    /* H-264：预测的下一窗口若已经落在本槽 dbuf 数据窗内，下一读会被 dbuf 快路径直接服务；
     * 此时再发 stage 预取只会重复设备读并在下一次预取时被记 Waste（进而 backoff 自锁）。
     * 结构性缓存复用判别，非负载特判：只跳过「目标已被缓存覆盖」的冗余预取。 */
    if (rdc != NULL && rdc->dbuf_valid != 0u && dec->cand_off != UINT64_MAX &&
        dec->cand_off >= rdc->dbuf_off &&
        dec->cand_off < rdc->dbuf_off + (uint64_t)rdc->dbuf_len) {
        return;
    }
    /* P0（task-263）：去掉角色硬门——角色只作为感知机特征/先验，由在线效用决定是否预取（不再按负载类型禁）。 */
    if (fh->map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK || fh->block_count == 0u) { return; }
    if (file_size == 0u || off >= file_size) { return; }
    stream_idx = (uint32_t)((slot->subject.a * 2654435761ull) % STFS_PRED_STREAMS);
    ahead = stfs_pred_budget_grant(ctx, (uint16_t)stream_idx, dec, off, len, file_size, &po);
    if (ahead == 0u || po >= file_size) { return; }
    if ((uint64_t)ahead > file_size - po) { ahead = (uint32_t)(file_size - po); }
    if (ahead < STFS_PRED_MIN_AHEAD) { return; }
    if (stfs_pred_stage_alloc(ctx, (uint16_t)stream_idx, slot->subject.a, slot->generation,
                              po, ahead, &sbuf, &sslot) == 0) { return; }
    cap = file_block_cap(ctx);
    if (cap == 0u) { stfs_pred_stage_drop(ctx, sslot); return; }
    rc = file_reader_init(ctx, fbuf, got, fh, &ws->rd);
    if (rc == STFS_OK) {
        ws->rd.ctx = ctx;
        ws->rd.payload = (uint8_t *)(uintptr_t)fbuf;
        ws->rd.payload_len = got;
        ws->rd.bbuf = NULL; ws->rd.bbytes = 0u; ws->rd.bidx = 0u; ws->rd.bcnt = 0u;
        ws->rd.req_left = 0u;
        rc = file_reader_seek(&ws->rd, (uint32_t)(po / (uint64_t)cap));
    }
    if (rc == STFS_OK && ctx->io_scratch != NULL && ctx->io_scratch_bytes >= 2u * ctx->payload_bytes) {
        ws->rd.bbuf = ctx->io_scratch;
        ws->rd.bbytes = ctx->io_scratch_bytes;
        ws->rd.bidx = 0u; ws->rd.bcnt = 0u;
    }
    fo = po;
    while (rc == STFS_OK && done < ahead) {
        uint64_t av = 0u;
        uint32_t take;
        rc = file_reader_avail(&ws->rd, fo, &av);
        if (rc != STFS_OK) { break; }
        if (av == 0u) { rc = STFS_ERR_CORRUPT; break; }
        take = (uint32_t)(((uint64_t)(ahead - done) > av) ? av : (uint64_t)(ahead - done));
        ws->rd.req_left = (uint64_t)(ahead - done);
        rc = file_reader_read(&ws->rd, fo, take, sbuf + done);
        if (rc != STFS_OK) { break; }
        fo += take; done += take;
    }
    if (rc != STFS_OK || done == 0u) { stfs_pred_stage_drop(ctx, sslot); return; }
    stfs_pred_stage_commit(ctx, sslot, done);
}

static stfs_status_t stfs_meta_file_read_impl(stfs_handle_t volume, const stfs_read_options_t *opts,
                                  stfs_read_result_t *out, stfs_meta_file_read_work_t *ws);

stfs_status_t stfs_meta_file_read(stfs_handle_t volume, const stfs_read_options_t *opts,
                                  stfs_read_result_t *out)
{
#ifdef STFS_DBG_IO_BANDS
    { extern unsigned long long g_stfs_dbg_fr_calls, g_stfs_dbg_fr_bytes;
      g_stfs_dbg_fr_calls++;
      if (opts != NULL && opts->segments != NULL && opts->segment_count > 0u) {
          unsigned int _q; for (_q = 0; _q < opts->segment_count; _q++) { g_stfs_dbg_fr_bytes += (unsigned long long)opts->segments[_q].length; } } }
#endif

    stfs_meta_context_t *work_ctx;
    stfs_meta_file_read_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    if (opts == NULL || out == NULL) return STFS_ERR_INVALID_ARG;
    /* H-18：把便宜的入参/句柄校验也移到 retire guard 之前（无效调用不产生 retire 副作用）。 */
    if (opts->verify != (uint32_t)STFS_VERIFY_NONE) return STFS_ERR_NOT_SUPPORTED;
    if (opts->segments == NULL || opts->segment_count == 0u) return STFS_ERR_INVALID_ARG;
    if (opts->base == NULL) return STFS_ERR_INVALID_ARG;
    {
        const stfs_meta_handle_slot_t *rslot = stfs_meta_slot_of(opts->handle, volume);
        if (rslot == NULL || rslot->kind != STFS_META_SLOT_FILE) return STFS_ERR_INVALID_HANDLE;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(work_ctx); if (_rrc != STFS_OK) { return _rrc; } }
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (stfs_meta_file_read_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_file_read_impl(volume, opts, out, ws);
    if (result == STFS_OK && opts->bypass_cache == 0u) {
        const stfs_meta_handle_slot_t *rslot = stfs_meta_slot_of(opts->handle, volume);
        if (rslot != NULL && rslot->kind == STFS_META_SLOT_FILE) {
            file_content_note_read(work_ctx, rslot, opts, out);
            stfs_meta_ctx_i(work_ctx)->work_used = mark;
            stfs_pred_app_prefetch_next(work_ctx, volume, rslot);
            return result;
        }
    }
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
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
    file_rd_meta_t *rdc;            /* ★C-root：本槽读元数据缓存（NULL = 无槽位/不可缓存） */
    uint8_t *dbuf = NULL;           /* F1：仅前 8 槽有 256K 数据窗；第 9+ 槽为 NULL */
    int cache_hit = 0;
    uint32_t det_win = 65536u;
    uint32_t fill_win = 65536u;
    stfs_pred_decision_t pred_dec;
    stfs_status_t rc;
    stfs_read_options_t ro2;          /* H-264：stage 前缀部分命中后，剩余读的局部选项视图 */
    stfs_buffer_segment_t seg2;
    uint64_t prefix_taken = 0u;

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
    rdc = file_rd_cache_get(ctx, slot);
    dbuf = (opts->bypass_cache == 0u) ? file_rd_dbuf_of(ctx, slot) : NULL;
    cache_hit = (opts->bypass_cache == 0u) ? file_rd_cache_hit(rdc, ctx, slot) : 0;
    if (opts->bypass_cache != 0u) { rdc = NULL; }
    if (cache_hit != 0) {
        at = rdc->at;
    } else {
        at.struct_size = STFS_META_ATTR_REC_BYTES;
        rc = file_attr_load(volume, slot, &at, &dv, &dh, ctx->obj_scratch, &got, &chunk_subj);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    /* 分段请求总长（溢出即拒，不静默绕回）。 */
    for (i = 0u; i < opts->segment_count; i++) {
        if (opts->segments[i].length > UINT64_MAX - requested) {
            return STFS_ERR_INVALID_ARG;
        }
        requested += opts->segments[i].length;
    }
    /* ★ v1.31.1（任务 158）：**读是强制的** —— 与别人持有的锁冲突 ⇒ 整次拒绝（-84）。
     * 为什么一次判完就够：段按 6479 行那条口径**顺序取自 `opts->offset`**，所以本次要读的文件
     *   范围就是 `[opts->offset, opts->offset + requested)` 这一段连续区间（不是"每个段各判一次"）。
     * 为什么必须放在这里：这是"任何读盘动作之前"最靠后的一个点 —— 再往后就已经动过设备了，
     *   那时再拒绝就谈不上"一个字节都没动"（契约 §⑤ ②）。空锁表时它是常数时间直接返回。 */
    rc = stfs_meta_file_lock_check(volume, opts->handle, opts->offset, requested, 0u);
    if (rc != STFS_OK) {
        return rc;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->repaired = 0u;
    out->bad_clusters = 0u;
    out->affected_count = 0u;
    out->affected = NULL;
    memset(&pred_dec, 0, sizeof(pred_dec));
    pred_dec.cand_off = UINT64_MAX;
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
    /* 2026-12-30：没有可交付字节（块对齐 EOF / 越过 EOF，或请求长度为 0）在参数、锁与
     *   EOF 口径校验之后直接如实返回 0 字节，不再建 reader / seek 到 index==block_count
     *   （旧实现让 file_reader_seek 把合法 EOF 当 CORRUPT）。不触碰调用方缓冲。 */
    if (readable == 0u || requested == 0u) {
        out->bytes_read = 0u;
        return STFS_OK;
    }
    /* task-10 P2：预测机访问事件（仅训练 detector/流状态，不预取；bypass_cache 整段跳过）。 */
    if (opts->bypass_cache == 0u) {
        uint32_t plen = (requested > (uint64_t)0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)requested;
        stfs_pred_app_on_read_ok(ctx, slot, opts->offset, plen, at.size_bytes);
        if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_STREAM) != 0) {
            stfs_pred_on_access_ex(ctx, slot, 0u, opts->offset, plen, at.size_bytes,
                                   (cache_hit != 0) ? 1u : 0u, &pred_dec);
        }
    }
    if (rdc != NULL && opts->bypass_cache == 0u) {
        uint64_t note_len = (requested < readable) ? requested : readable;
        det_win = file_rd_det_note(rdc, slot, opts->offset, note_len);
    }
    fill_win = (det_win > 262144u) ? 262144u : det_win;
    if (fill_win < 65536u) { fill_win = 65536u; }
    /* ★C-root-2：命中每槽 64 KiB 数据窗时直接内存交付（4KiB/IRP 顺序读不再每笔打设备）。 */
    if (cache_hit != 0) { stfs_meta_dbg_rd_cache_hit += 1ull; }
    if (cache_hit != 0 && dbuf != NULL && rdc->dbuf_valid != 0u && requested != 0u &&
        opts->offset >= rdc->dbuf_off &&
        (uint64_t)rdc->dbuf_len >= (opts->offset - rdc->dbuf_off) + requested &&
        readable >= requested) {
        uint64_t rel = opts->offset - rdc->dbuf_off;
        uint64_t remaining = requested;
        stfs_meta_dbg_rd_win_hit += 1ull;
        uint32_t si;
        for (si = 0u; si < opts->segment_count && remaining > 0u; si++) {
            uint64_t want = opts->segments[si].length;
            if (want > remaining) { want = remaining; }
            memcpy(opts->base + (size_t)opts->segments[si].offset,
                   dbuf + (size_t)rel, (size_t)want);
            rel += want; remaining -= want;
        }
        out->bytes_read = requested;
        /* P0：即使本次读由 rdc/dbuf 快路径直接命中，也走预测机出口（stage 预取/效用反馈），
         * 否则顺序/拷贝负载在快路径上永远看不到预取与学习反馈。用已校验的 rdc 头载荷，零额外设备读。 */
        file_pred_prefetch_impl(ctx, slot, ws, &rdc->fh, rdc->fbuf, rdc->pgot, &pred_dec,
                                rdc, at.size_bytes, opts->offset,
                                (requested > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)requested);
        return STFS_OK;
    }
    /* 取文件对象载荷（含两种布局的入口指针）。★C-root：命中缓存则跳过盘读 + 头校验。 */
    if (cache_hit != 0) {
        if (rdc->pgot > (uint32_t)sizeof(ws->fbuf)) { STFS_RET_CORRUPT(); }
        memcpy(ws->fbuf, rdc->fbuf, (size_t)rdc->pgot);
        got = rdc->pgot;
        fh = rdc->fh;
    } else if (stfs_pred_app_head_get(ctx, slot, ws->fbuf, &got, &fh) != 0) {
        /* task-11 L2a：app_head 命中（subject/epoch/txn 标签已校验，filehead_validate 已过）；省一次对象读。 */
        /* task-282（卫生）：app_head_get 只写前 got 字节；把 got 之后尾部清零，不把上一帧残留带进后续路径。 */
        if (got < (uint32_t)sizeof(ws->fbuf)) {
            (void)memset(ws->fbuf + got, 0, (size_t)sizeof(ws->fbuf) - (size_t)got);
        }
    } else {
        for (i = 0u; i < sizeof(ws->fbuf); i++) {
            ws->fbuf[i] = 0u;
        }
        rc = stfs_meta_subject_read_core(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, NULL);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (fh.block_kind == 0u) {
        STFS_RET_CORRUPT();   /* size != 0 却报"无数据" ⇒ 头与属性记录打架 */
    }
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
        /* ★task-227：map3 —— CKI4 表 + 连续数据区的压缩读路径；不建块链 reader（块链语义不适用）。 */
        return file_cm_read_opts(ctx, &fh, at.size_bytes, opts, readable, out);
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
    } else if (cache_hit == 0 && file_head_is_v2(&fh) != 0u) {
        /*
         * ★ v2：**以位置映射为权威**校验块序（链只作交叉校验）——
         *   闭合 R1b 崩溃窗口：末块 next 已改成"待提交的新块"时，已提交的旧头 + 旧映射
         *   仍完整描述旧文件 ⇒ 必须读得出来（v1 判据⑥ 在这里会把可读状态误判成 CORRUPT）。
         *   其余牙齿（指针域内 / 已分配 / used≤cap / 非末块满 / 非末块 next 交叉校验 / Σused≥size）
         *   逐条保留在 `file_map_validate` 里。
         */


        if (ctx->map_validate_scope == (uint8_t)STFS_META_MAP_SCOPE_FULL) {
            rc = file_map_validate_stream(ctx, &fh, 1u, 0u, (uint64_t)fh.block_count,
                                          1u, at.size_bytes);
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
            rc = file_map_validate_stream(ctx, &fh, 1u, rb0, rb1, 0u, 0u);
        }
        if (rc != STFS_OK) {
            return rc;
        }
        /*
         * ★ 三源一致（Lead 2026-11-13）：**映射块数 == fh.block_count == ceil(size / cap)**。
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
            uint64_t map_blocks = (uint64_t)fh.block_count;   /* 流式校验已判 Σ段长 == block_count */
            uint64_t mb_cap = (uint64_t)file_block_cap(ctx);
            uint64_t size_blocks = (mb_cap == 0u) ? 0u : ((at.size_bytes + mb_cap - 1u) / mb_cap);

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
    /* R2 write-after patch（store-forwarding）：写成功时只保留并 patch 了 dbuf 字节，
     * 元数据链已在上方按新提交完整重建/校验 ⇒ 命中窗口即可内存交付，不再重读数据。 */
    if (rdc != NULL && dbuf != NULL && opts->bypass_cache == 0u && cache_hit == 0 &&
        rdc->dbuf_patch_valid != 0u && rdc->dbuf_patch_block == 1u &&
        rdc->dbuf_patch_txn == ctx->ledger.txn_id &&
        rdc->dbuf_patch_epoch == stfs_meta_ctx_i(ctx)->cache_epoch &&
        rdc->dbuf_patch_gen == slot->generation &&
        file_rd_subject_eq(&rdc->dbuf_patch_subject, &slot->subject) != 0 &&
        fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK &&
        at.size_bytes == rdc->dbuf_patch_size && requested != 0u &&
        opts->offset >= rdc->dbuf_off &&
        (uint64_t)rdc->dbuf_len >= (opts->offset - rdc->dbuf_off) + requested &&
        readable >= requested) {
        uint64_t rel = opts->offset - rdc->dbuf_off;
        uint64_t remaining = requested;
        uint32_t si;

        for (si = 0u; si < opts->segment_count && remaining > 0u; si++) {
            uint64_t want = opts->segments[si].length;
            if (want > remaining) { want = remaining; }
            memcpy(opts->base + (size_t)opts->segments[si].offset,
                   dbuf + (size_t)rel, (size_t)want);
            rel += want; remaining -= want;
        }
        rdc->txn = ctx->ledger.txn_id;
        rdc->epoch = stfs_meta_ctx_i(ctx)->cache_epoch;
        rdc->gen = slot->generation;
        rdc->subject = slot->subject;
        rdc->at = at;
        rdc->fh = fh;
        if (got <= (uint32_t)sizeof(rdc->fbuf)) {
            memcpy(rdc->fbuf, ws->fbuf, (size_t)got);
            rdc->pgot = got;
            rdc->valid = 1u;
        } else {
            rdc->valid = 0u;
        }
        rdc->rd_valid = 0u;
        rdc->dbuf_valid = 1u;
        rdc->dbuf_patch_valid = 0u;
        stfs_meta_dbg_dbuf_patch_hit += 1ull;
        stfs_meta_dbg_rd_win_hit += 1ull;
        out->bytes_read = requested;
        file_pred_prefetch_impl(ctx, slot, ws, &fh, ws->fbuf, got, &pred_dec,
                                rdc, at.size_bytes,
                                opts->offset, (requested > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)requested);
        return STFS_OK;
    }
    /* task-11 L2b：内容捷径（ZERO/ALIAS）——在映射/范围校验之后、读者读数据簇之前短路。 */
    if (file_content_read_shortcut(ctx, slot, opts, &at, &fh, requested, readable, out) != 0) {
        return STFS_OK;
    }
    if (pack_member_rd == 0u && requested != 0u && readable >= requested &&
        opts->bypass_cache == 0u &&
        fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK &&
        stfs_pred_sub_on(ctx, STFS_PRED_BIT_STAGE) != 0 &&
        (requested <= (uint64_t)STFS_PRED_WIN_BYTES || opts->segment_count == 1u)) {
        const uint8_t *ssrc = NULL;
        uint32_t ask = (requested > (uint64_t)STFS_PRED_WIN_BYTES)
                           ? STFS_PRED_WIN_BYTES : (uint32_t)requested;
        uint32_t take = stfs_pred_stage_take(ctx, slot, opts->offset, ask,
                                             (opts->segment_count == 1u) ? 1u : 0u, &ssrc);
        if (take != 0u && (uint64_t)take >= requested) {
            uint64_t remaining = requested, rel = 0u;
            uint32_t si;
            for (si = 0u; si < opts->segment_count && remaining > 0u; si++) {
                uint64_t want = opts->segments[si].length;
                if (want > remaining) { want = remaining; }
                memcpy(opts->base + (size_t)opts->segments[si].offset,
                       ssrc + (size_t)rel, (size_t)want);
                rel += want; remaining -= want;
            }
            out->bytes_read = requested;
            file_pred_prefetch_impl(ctx, slot, ws, &fh, ws->fbuf, got, &pred_dec,
                                    rdc, at.size_bytes, opts->offset, (uint32_t)requested);
            return STFS_OK;
        } else if (take != 0u) {
            /* H-264：大读只被 stage 覆盖前缀 —— 先拷已消费前缀，剩余请求走原路径（不重复读前缀）。
             *   仅单段路径允许部分命中（多段仍只走整段命中）。 */
            uint8_t *dst0 = opts->base + (size_t)opts->segments[0].offset;
            uint64_t prefix = (uint64_t)take;

            memcpy(dst0, ssrc, (size_t)take);
            ro2 = *opts;
            seg2 = opts->segments[0];
            seg2.offset = 0u;
            seg2.length = requested - prefix;
            ro2.offset = opts->offset + prefix;
            ro2.base = dst0 + prefix;
            ro2.segments = &seg2;
            ro2.segment_count = 1u;
            opts = &ro2;
            requested -= prefix;
            readable -= prefix;
            prefix_taken = prefix;
        }
    }
    if (pack_member_rd == 0u) {
        int rd_reused = 0;
        rc = STFS_OK;
        if (cache_hit != 0 && rdc->rd_valid != 0u &&
            fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK &&
            opts->offset >= rdc->rd.cur_off) {
            ws->rd = rdc->rd;
            ws->rd.ctx = ctx;
            ws->rd.payload = ws->fbuf;
            ws->rd.payload_len = got;
            ws->rd.bbuf = NULL;
            ws->rd.bbytes = 0u;
            ws->rd.bidx = 0u;
            ws->rd.bcnt = 0u;
            ws->rd.req_left = 0u;
            rd_reused = 1;
        }
        if (rd_reused == 0) {
        rc = file_reader_init(ctx, ws->fbuf, got, &fh, &ws->rd);
         /* 2026-12-03(判据③a)：不必从块 0 逐块走到目标位置——按映射段表直接定位。
          *   开关 g_file_reader_seek（**当前默认 1 = 新行为**）；0 = 逐字旧行为（完全走原来的前进路径）。
          *   （本注释此前写"默认 0"，与代码相反；审计 §4 已登记为文档漂移。） */
        if (g_file_reader_seek != 0 && opts->offset != 0u) {
            uint32_t cap_seek = file_block_cap(ctx);
            if (cap_seek != 0u) {
                rc = file_reader_seek(&ws->rd, (uint32_t)(opts->offset / (uint64_t)cap_seek));
                if (rc != STFS_OK) {
                    return rc;
                }
            }
        }
        }
        g_file_rd_gate_n++;   /* task-84 取证：走到批读闸门（含闸门不成立的情况） */
        if (rc == STFS_OK && g_file_read_mode != 0 && ctx->io_scratch != NULL &&
            ctx->io_scratch_bytes >= 2u * ctx->payload_bytes) {
            g_file_rd_gate_ok_n++;   /* task-84 取证：闸门成立 ⇒ bbuf 真的挂上 */
            /* ★2026-12-03（判据②）：用户读路径挂批量缓冲（调用方的 io_scratch，尺寸有界）。
             *   只在这一条路径上挂：写路径的回读等仍逐块读，避免两处共用同一块 scratch 打架。 */
            ws->rd.bbuf = ctx->io_scratch;
            ws->rd.bbytes = ctx->io_scratch_bytes;
            ws->rd.bidx = 0u;
            ws->rd.bcnt = 0u;
        }
        /* ★C-root：复用缓存 reader 时不挂 bbuf —— bcnt 跨调用已清，若每笔 4KiB 都
         *   重新批读 16 块 = 每笔多读 64KiB（实测会把顺序小读拖慢 16×）。
         *   复用路径按单块读（数据块仍走存储 CRC 校验）；仅 cache miss 首笔用批读。 */
        if (rd_reused != 0 && requested <= 65536u) {
            ws->rd.bbuf = NULL;
            ws->rd.bbytes = 0u;
            ws->rd.bidx = 0u;
            ws->rd.bcnt = 0u;
        }
        if (rc != STFS_OK) {
            return rc;
        }
    }
    /* ★C-root-2：小请求（<=64KiB）且当前 64KiB 数据窗未覆盖 ⇒ 用 reader 批量读一次填窗，
     *   本次与后续顺序 4KiB 都从内存交付；写事务/槽代数变即失效（txn 键）。 */
    if (pack_member_rd == 0u && rdc != NULL && dbuf != NULL && requested != 0u && requested <= fill_win &&
        readable >= requested && fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK &&
        at.size_bytes > opts->offset &&
        !(cache_hit != 0 && rdc->dbuf_valid != 0u && opts->offset >= rdc->dbuf_off &&
          (uint64_t)rdc->dbuf_len >= (opts->offset - rdc->dbuf_off) + requested)) {
        uint64_t left = at.size_bytes - opts->offset;
        uint32_t want = (left > (uint64_t)fill_win) ? fill_win : (uint32_t)left;
        if (want < requested) { want = (uint32_t)requested; }   /* 防御：fill_win >= requested */
        uint64_t fo = opts->offset;
        uint32_t done = 0u;
        if (ctx->io_scratch != NULL && ctx->io_scratch_bytes >= 2u * ctx->payload_bytes) {
            ws->rd.bbuf = ctx->io_scratch;
            ws->rd.bbytes = ctx->io_scratch_bytes;
            ws->rd.bidx = 0u;
            ws->rd.bcnt = 0u;
        }
        while (done < want) {
            uint64_t av = 0u;
            uint32_t take;
            rc = file_reader_avail(&ws->rd, fo, &av);
            if (rc != STFS_OK) { return rc; }
            if (av == 0u) { STFS_RET_CORRUPT(); }
            take = (uint32_t)(((uint64_t)(want - done) > av) ? av : (want - done));
            ws->rd.req_left = (uint64_t)(want - done);
            rc = file_reader_read(&ws->rd, fo, take, dbuf + done);
            if (rc != STFS_OK) { return rc; }
            fo += take; done += take;
        }
        rdc->dbuf_off = opts->offset;
        rdc->dbuf_len = done;
        rdc->dbuf_valid = 1u;
        rdc->dbuf_patch_valid = 0u;
        stfs_meta_dbg_rd_win_fill += 1ull;
        if (done > 131072u) { stfs_meta_dbg_pref_256 += 1ull; }
        else if (done > 65536u) { stfs_meta_dbg_pref_128 += 1ull; }
        rdc->txn = ctx->ledger.txn_id;
        rdc->epoch = stfs_meta_ctx_i(ctx)->cache_epoch;
        rdc->gen = slot->generation;
        rdc->subject = slot->subject;
        rdc->at = at;
        rdc->fh = fh;
        memcpy(rdc->fbuf, ws->fbuf, (size_t)got);
        rdc->pgot = got;
        rdc->valid = 1u;
        if (ws->rd.mode == 2u) {
            rdc->rd = ws->rd;
            rdc->rd.ctx = ctx;
            rdc->rd.payload = rdc->fbuf;
            rdc->rd.bbuf = NULL;
            rdc->rd.bbytes = 0u;
            rdc->rd.bidx = 0u;
            rdc->rd.bcnt = 0u;
            rdc->rd.req_left = 0u;
            rdc->rd_valid = 1u;
        } else {
            rdc->rd_valid = 0u;
        }
        {
            uint64_t rel = 0u;
            uint64_t remaining = requested;
            uint32_t si;
            for (si = 0u; si < opts->segment_count && remaining > 0u; si++) {
                uint64_t w2 = opts->segments[si].length;
                if (w2 > remaining) { w2 = remaining; }
                memcpy(opts->base + (size_t)opts->segments[si].offset, dbuf + (size_t)rel, (size_t)w2);
                rel += w2; remaining -= w2;
            }
        }
        out->bytes_read = requested;
        out->bytes_read += prefix_taken;
        file_pred_prefetch_impl(ctx, slot, ws, &fh, ws->fbuf, got, &pred_dec,
                                rdc, at.size_bytes,
                                opts->offset, (requested > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)requested);
        return STFS_OK;
    }
    /* 按段填充：文件字节从 `opts->offset` 起顺序取，段 i 落在 `base + segments[i].offset`。 */
    {
        uint64_t remaining = readable;
        uint64_t file_off = opts->offset;
        uint32_t filled_total = 0u;
        /* ★2026-12-14（过读修复）：**本次读调用总共会交付多少字节** = min(请求长度, 可读长度)。
         *   不能拿 `remaining` 当"本次剩余"——它初值是 `readable`（从 offset 到 EOF 的**全部**
         *   可读字节），与本次请求长度无关；4 KiB 请求下它仍是 1 MiB，夹了等于没夹。 */
        const uint64_t req_total = (requested < readable) ? requested : readable;

        for (i = 0u; i < opts->segment_count && remaining > 0u; i++) {
            uint64_t want = opts->segments[i].length;
            uint8_t *dst = opts->base + (size_t)opts->segments[i].offset;
            uint64_t done = 0u;

            if (want > remaining) {
                want = remaining;
            }
            /*
             * 链上按**块**搬运：`file_reader_read` 不跨块（跨块请求会被它判为
             * 调用方语义错），因此按块边界分片，块边界由 `file_reader_avail` 给出。
             * ★2026-12-14：这里是**唯一**的交付循环 —— 合并前「整段」走
             *   `file_reader_read_multi`、「逐块」走下面这段 while，两者循环体逐字相同
             *   （take 的上界本来就被 `avail` 卡住），所以合成一个循环；交付粒度不再由
             *   开关决定，模式只决定上面挂不挂批缓冲（`g_file_read_mode`）。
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
                /* ★2026-12-14（过读修复）：告诉批读层「本次读调用还剩多少字节」——
                 *   req_total 是本次调用总共会交付的字节（min(请求, 可读)），减去已交付
                 *   （filled_total 跨段累计）就是"从 file_off 起本次还要读多少"。
                 *   批窗口据此把预读夹到本次交付范围内（下限 16 簇，见 file_reader_read）。 */
                ws->rd.req_left = req_total - (uint64_t)filled_total;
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
        out->bytes_read = (uint64_t)filled_total + prefix_taken;
    }
    /* ★C-root：成功读完把 attr/头载荷/reader（v2 映射）写回槽缓存；txn 变即失效。 */
    if (rdc != NULL && opts->bypass_cache == 0u && got <= (uint32_t)sizeof(rdc->fbuf) &&
        fh.map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_PACK &&
        fh.map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
        rdc->txn = ctx->ledger.txn_id;
        rdc->epoch = stfs_meta_ctx_i(ctx)->cache_epoch;
        rdc->gen = slot->generation;
        rdc->subject = slot->subject;
        rdc->at = at;
        rdc->fh = fh;
        memcpy(rdc->fbuf, ws->fbuf, (size_t)got);
        rdc->pgot = got;
        rdc->valid = 1u;
        if (ws->rd.mode == 2u) {
            rdc->rd = ws->rd;
            rdc->rd.ctx = ctx;
            rdc->rd.payload = rdc->fbuf;
            rdc->rd.bbuf = NULL;
            rdc->rd.bbytes = 0u;
            rdc->rd.bidx = 0u;
            rdc->rd.bcnt = 0u;
            rdc->rd.req_left = 0u;
            rdc->rd_valid = 1u;
        } else {
            rdc->rd_valid = 0u;
        }
    }
    file_pred_prefetch_impl(ctx, slot, ws, &fh, ws->fbuf, got, &pred_dec,
                            rdc, at.size_bytes,
                            opts->offset, (requested > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)requested);
    return STFS_OK;
}

/* ==========================================================================
 * ★task-227：map3 移交（压缩重排）—— 40 侧的写/提交入口（唯一）
 *
 * 顺序与写路径同一套 CoW 纪律（先新后旧；只有提交点换头）：
 *   ① 读原内容（走本层读路径；旧布局 NONE/BLOCK**与 PACK 成员**可，见 task-236a ——
 *      PACK 成员的旧数据由读路径按 pack 行表读，撤出后的整包重建交给 5-α file_pack_after_evict；
 *      已是 map3（CHUNK）如实 NOT_SUPPORTED：本入口不做就地重压）；
 *   ② 在调用方缓冲里压缩（chunk_write 唯一实现；不写盘）→ data run / CKI4 表 / 源哈希；
 *   ③ 批准闸门 = chunk_handoff 的 stfs_ch_approval_gate（唯一实现）：没批/记录不配就把
 *      记录自己封的 CRC 判死（STALE）⇒ 本层直接 NOT_SUPPORTED，**一个簇都不分**；
 *      SKIP（省簇不达标）⇒ 原样返回 status=1，不写盘；
 *   ④ 分配两个**连续**簇段（data / table；不连续 ⇒ 归还并 NO_SPACE，不偷偷打散）；
 *      stfs_cw_bind_data_first 把 data_first 回填进 CKI4；
 *   ⑤ 写两段载荷（30 字节范围 IO 封簇头 CRC）→ 内存读回校验（stfs_cw_verify）+ 真盘表校验；
 *   ⑥ 同一事务提交「父目录属性记录 + 新文件头（map_version=3）」；失败 ⇒ abort + 归还新簇
 *      （旧头/旧数据一个字节没动）；
 *   ⑦ 提交成功后才释放旧布局的簇（BLOCK ⇒ file_map_release；PACK ⇒ 交给 5-α 的
 *      file_pack_after_evict 重建/解散/死包 + 5-γ 冷却面；NONE ⇒ 无）。
 * ========================================================================== */
static stfs_status_t file_cm_run_write(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                       uint64_t b_off, uint32_t len, const uint8_t *src)
{
    uint32_t done = 0u;

    if (ctx->payload_bytes == 0u) { return STFS_ERR_NOT_SUPPORTED; }
    while (done < len) {
        uint64_t rel = b_off + (uint64_t)done;
        uint64_t cl = (uint64_t)first + rel / (uint64_t)ctx->payload_bytes;
        uint32_t intra = (uint32_t)(rel % (uint64_t)ctx->payload_bytes);
        uint32_t take = ctx->payload_bytes - intra;
        stfs_status_t rc;

        if (take > len - done) { take = len - done; }
        if (cl >= ctx->storage.cluster_count) { return STFS_CORRUPT_CODE(); }
        rc = file_block_io(ctx, (stfs_cluster_t)cl, intra, take, NULL, src + done, 0u);
        if (rc != STFS_OK) { return rc; }
        done += take;
    }
    return STFS_OK;
}

static stfs_status_t file_cw_rc(int32_t e)
{
    switch (e) {
    case STFS_CW_OK:              return STFS_OK;
    case STFS_CW_ERR_BAD_ARG:     return STFS_ERR_INVALID_ARG;
    case STFS_CW_ERR_NOT_SUPPORTED: return STFS_ERR_NOT_SUPPORTED;
    case STFS_CW_ERR_NO_SPACE:    return STFS_ERR_NO_SPACE;
    case STFS_CW_ERR_WORKSPACE:   return STFS_ERR_INVALID_ARG;
    default:                      return STFS_ERR_CORRUPT;
    }
}

typedef struct file_compress_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
    uint8_t fhbuf[STFS_META_FILEHEAD_BYTES];
} file_compress_work_t;

/* ★task-236a：PACK 成员移交提交后的撤出重建入口（定义在本文件后段；唯一实现，不另写 pack 释放）。 */
static stfs_status_t file_pack_after_evict(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                           stfs_cluster_t old_pack, uint64_t evicted_file_id);

static stfs_status_t file_compress_handoff_impl(stfs_handle_t volume, stfs_handle_t file,
                                                const stfs_meta_compress_req_t *req,
                                                const stfs_meta_compress_io_t *io,
                                                stfs_meta_compress_result_t *out,
                                                file_compress_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_file_attrs_t at;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_subject_t chunk_subj;
    stfs_meta_file_head_t fh;
    stfs_read_options_t ro;
    stfs_read_result_t rr;
    stfs_buffer_segment_t seg;
    stfs_cw_options_t cw;
    stfs_cw_io_t cwio;
    stfs_cw_result_t cwr;
    stfs_ch_job_t job;
    stfs_ch_approval_t ap;
    file_chain_seg_t dseg[1];
    file_chain_seg_t tseg[1];
    stfs_txn_id_t txn = 0u;
    stfs_seq_t seq = 0u;
    stfs_subject_t *acc;             /* H-37：ctx->dir_scratch（原栈 320 B） */
    uint32_t ac = 8u;
    uint32_t got = 0u;
    uint32_t pgot = 0u;
    uint32_t i;
    uint32_t k;
    uint32_t minsav;
    uint32_t dn = 0u;
    uint32_t dg = 0u;
    uint32_t tn = 0u;
    uint32_t tg = 0u;
    uint32_t tcl;
    uint32_t pages = 0u;
    uint32_t bad_off = 0u;
    uint32_t maxc = 0u;
    stfs_cluster_t data_first = 0u;
    stfs_cluster_t table_first = 0u;
    uint64_t size;
    int32_t irc;
    uint32_t cg_saved = 0u, cg_forced = 0u;
    stfs_status_t rc;

    if (req == NULL || io == NULL || out == NULL) { return STFS_ERR_INVALID_ARG; }
    if (req->struct_size != (uint32_t)sizeof(*req) || io->struct_size != (uint32_t)sizeof(*io)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx == NULL || ctx->obj_scratch == NULL) { return STFS_ERR_INVALID_HANDLE; }
    acc = (stfs_subject_t *)(void *)stfs_meta_ctx_i(ctx)->dir_scratch;
    slot = stfs_meta_slot_of(file, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) { return STFS_ERR_INVALID_HANDLE; }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) { return rc; }
    k = req->chunk_pages;
    if (k == 0u) { k = 4u; }
    if (k != 1u && k != 2u && k != 4u && k != 8u) { return STFS_ERR_INVALID_ARG; }
    minsav = req->min_saving_permille;
    if (minsav == 0u) { minsav = STFS_CW_DEFAULT_MIN_SAVING_PERMILLE; }
    if (minsav > 1000u) { return STFS_ERR_INVALID_ARG; }

    at.struct_size = STFS_META_ATTR_REC_BYTES;
    rc = file_attr_load(volume, slot, &at, &dv, &dh, ctx->obj_scratch, &pgot, &chunk_subj);
    if (rc != STFS_OK) { return rc; }
    size = at.size_bytes;
    if (size == 0u || size > 0x7FFFFFFFull) { return STFS_ERR_NOT_SUPPORTED; }
    for (i = 0u; i < (uint32_t)sizeof(ws->fbuf); i++) { ws->fbuf[i] = 0u; }
    rc = stfs_meta_subject_read_core(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, NULL);
    if (rc != STFS_OK) { return rc; }
    rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
    if (rc != STFS_OK) { return rc; }
    /*
     * ★task-236a：PACK 成员**放行**（PACK 成员移植）—— 源内容由本层读路径（stfs_meta_file_read）
     *   按 pack 行表读出；提交后旧 pack 的归属交给 5-α 的 file_pack_after_evict()（不在这里另写释放）。
     * 已是 map3（CHUNK）仍如实拒：本入口不做就地重压（换参数/形状先改写或截断成块链再移交）。
     */
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK && slot->has_parent == 0u) {
        return STFS_ERR_NOT_SUPPORTED;   /* PACK 成员无父目录 ⇒ 无法撤出重建（不猜归属） */
    }
    if (io->src == NULL || io->data == NULL || io->table == NULL || io->scratch == NULL ||
        io->page_buf == NULL || io->lz4_workspace == NULL) { return STFS_ERR_INVALID_ARG; }
    if ((uint64_t)io->src_cap < size) { return STFS_ERR_BUFFER_TOO_SMALL; }
    if (io->data_cap < stfs_cw_data_bytes_max((uint32_t)size)) { return STFS_ERR_BUFFER_TOO_SMALL; }
    if (io->table_cap < stfs_cw_table_bytes_needed((uint32_t)size, k)) { return STFS_ERR_BUFFER_TOO_SMALL; }
    if (io->scratch_cap < (uint32_t)STFS_CW_SCRATCH_BYTES) { return STFS_ERR_BUFFER_TOO_SMALL; }
    if (io->page_buf_cap < (uint32_t)STFS_CW_PAGE_BYTES) { return STFS_ERR_BUFFER_TOO_SMALL; }
    if (io->lz4_workspace_bytes < (uint32_t)STFS_LZ4_WORKSPACE_BYTES ||
        (((uintptr_t)io->lz4_workspace) & 3u) != 0u) { return STFS_ERR_INVALID_ARG; }

    memset(&ro, 0, sizeof(ro));
    ro.struct_size = (uint32_t)sizeof(ro);
    ro.handle = file;
    ro.offset = 0u;
    ro.base = io->src;
    ro.segment_count = 1u;
    ro.verify = 0u;
    ro.allow_partial = 0u;
    ro.bypass_cache = 0u;
    seg.offset = 0u;
    seg.length = size;
    ro.segments = &seg;
    memset(&rr, 0, sizeof(rr));
    rr.struct_size = (uint32_t)sizeof(rr);
    rc = stfs_meta_file_read(volume, &ro, &rr);
    if (rc != STFS_OK) { stfs_debug_site = "cm-src-read"; return rc; }
    if (rr.bytes_read != size) { stfs_debug_site = "cm-src-len"; return STFS_ERR_CORRUPT; }
    stfs_debug_site = "cm-src-ok";

    memset(&cw, 0, sizeof(cw));
    cw.struct_size = (uint32_t)sizeof(cw);
    cw.chunk_pages = k;
    cw.data_first_cluster = 0u;
    cw.min_saving_permille = minsav;
    cw.flags = 0u;
    memset(&cwio, 0, sizeof(cwio));
    cwio.data_out = io->data;  cwio.data_cap = io->data_cap;
    cwio.table_out = io->table; cwio.table_cap = io->table_cap;
    cwio.scratch = io->scratch; cwio.scratch_cap = io->scratch_cap;
    cwio.page_buf = io->page_buf; cwio.page_buf_cap = io->page_buf_cap;
    cwio.lz4_workspace = io->lz4_workspace;
    cwio.lz4_workspace_bytes = io->lz4_workspace_bytes;
    memset(&cwr, 0, sizeof(cwr));
    irc = stfs_cw_compress(io->src, (uint32_t)size, &cw, &cwio, &cwr);
    stfs_debug_site = "cm-compress-ret";
    if (irc == STFS_CW_SKIP) {
        out->status = 1u;
        out->file_size = (uint32_t)size;
        out->chunk_pages = k;
        out->saved_permille = cwr.saved_permille;
        out->source_crc32c = cwr.source_crc32c;
        out->verify_pages = cwr.verify_pages;
        return STFS_OK;
    }
    if (irc != STFS_CW_OK) { return file_cw_rc(irc); }

    /* 批准闸门（唯一实现）：记录身份字段必须与本次源一致、封口 CRC 必须吻合、job/尺寸一致。 */
    memset(&job, 0, sizeof(job));
    memset(&ap, 0, sizeof(ap));
    job.job_id = req->job_id;
    job.file_size = (uint32_t)size;
    job.chunk_pages = k;
    job.min_saving_permille = minsav;
    job.orig_first_cluster = (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK)
                                 ? (uint64_t)fh.first_blk : 0u;
    job.orig_clusters = 0u;
    ap.job_id = req->job_id;
    ap.src_size = (uint32_t)size;
    ap.src_crc32c = cwr.source_crc32c;
    ap.src_fnv1a = cwr.source_fnv1a;
    ap.approver_id = req->approver_id;
    ap.approved_at_ms = req->approved_at_ms;
    ap.approved = req->approved;
    ap.record_crc32c = req->record_crc32c;
    irc = stfs_ch_approval_gate(&job, &ap);
    stfs_debug_site = "cm-gate";
    if (irc != STFS_CH_OK) { return STFS_ERR_NOT_SUPPORTED; }

    /* 分配两段连续簇（data / table）；不连续 ⇒ 归还 + NO_SPACE（不偷偷打散成多段）。 */
    tcl = (cwr.table_bytes + (uint32_t)STFS_CR_CLUSTER_PAYLOAD - 1u) / (uint32_t)STFS_CR_CLUSTER_PAYLOAD;
    if (cwr.data_clusters == 0u || tcl == 0u) { return STFS_ERR_CORRUPT; }
    rc = file_alloc_blocks(ctx, cwr.data_clusters, dseg, 1u, &dn, &dg);
    if (rc != STFS_OK) { return rc; }
    if (dg != cwr.data_clusters || dn != 1u) {
        file_chain_release_segs(ctx, dseg, dn);
        return STFS_ERR_NO_SPACE;
    }
    rc = file_alloc_blocks(ctx, tcl, tseg, 1u, &tn, &tg);
    if (rc != STFS_OK) {
        file_chain_release_segs(ctx, dseg, dn);
        return rc;
    }
    if (tg != tcl || tn != 1u) {
        file_chain_release_segs(ctx, tseg, tn);
        file_chain_release_segs(ctx, dseg, dn);
        return STFS_ERR_NO_SPACE;
    }
    data_first = dseg[0].first;
    table_first = tseg[0].first;
    stfs_debug_site = "cm-alloc-ok";
    irc = stfs_cw_bind_data_first(io->table, cwr.table_bytes, data_first);
    if (irc != STFS_CW_OK) {
        file_chain_release_segs(ctx, tseg, tn);
        file_chain_release_segs(ctx, dseg, dn);
        return file_cw_rc(irc);
    }
    rc = file_cm_run_write(ctx, data_first, 0u, cwr.data_bytes, io->data);
    if (rc == STFS_OK) {
        rc = file_cm_run_write(ctx, table_first, 0u, cwr.table_bytes, io->table);
    }
    if (rc != STFS_OK) {
        file_chain_release_segs(ctx, tseg, tn);
        file_chain_release_segs(ctx, dseg, dn);
        return rc;
    }
    stfs_debug_site = "cm-wdata-ok";
    /* 读回校验：内存里逐页比对（chunk_write 唯一实现）+ 真盘表校验（整表 CRC/描述符链）。 */
    irc = stfs_cw_verify(io->table, cwr.table_bytes, io->data, cwr.data_bytes, io->src, (uint32_t)size,
                         io->page_buf, io->page_buf_cap, &pages, &bad_off, &maxc);
    stfs_debug_site = "cm-verify";
    if (irc != STFS_CW_OK || bad_off != STFS_CW_NO_BAD_OFFSET) {
        file_chain_release_segs(ctx, tseg, tn);
        file_chain_release_segs(ctx, dseg, dn);
        return STFS_ERR_CORRUPT;
    }
    {
        file_cm_info_t cinfo;

        memset(&cinfo, 0, sizeof(cinfo));
        rc = file_cm_validate(ctx, table_first, cwr.chunk_count, size, &cinfo);
        if (rc != STFS_OK) {
            file_chain_release_segs(ctx, tseg, tn);
            file_chain_release_segs(ctx, dseg, dn);
            return rc;
        }
    }

    if (stfs_meta_filehead_init(ws->fhbuf, (uint32_t)sizeof(ws->fhbuf)) == 0u) {
        file_chain_release_segs(ctx, tseg, tn);
        file_chain_release_segs(ctx, dseg, dn);
        return STFS_ERR_NO_SPACE;
    }
    filehead_put_fields(ws->fhbuf, 0u, 1u, 0u, cwr.chunk_count);
    file_wr_u32(ws->fhbuf + STFS_META_FILE_OFF_MAP_VERSION,
                (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK);
    file_wr_u64(ws->fhbuf + STFS_META_FILE_OFF_MAP_BLK, (uint64_t)table_first);
    /* 读路径用过 obj_scratch ⇒ 提交前**重新**载入父目录块（上面的教训：任何对象读都会冲掉它）。 */
    at.struct_size = STFS_META_ATTR_REC_BYTES;
    rc = file_attr_load(volume, slot, &at, &dv, &dh, ctx->obj_scratch, &pgot, &chunk_subj);
    if (rc != STFS_OK) {
        file_chain_release_segs(ctx, tseg, tn);
        file_chain_release_segs(ctx, dseg, dn);
        return rc;
    }
    at.size_bytes = size;
    at.alloc_bytes = (uint64_t)(cwr.data_clusters + tcl) * (uint64_t)ctx->ledger.cluster_size;
    at.reserved_bytes = 0u;
    at.modified_ns = stfs_meta_now_ns(ctx);
    rc = stfs_meta_attrs_area_put_v1_any(ctx->obj_scratch + dh.attrs_off, dh.attrs_cap,
                                      stfs_meta_attr_stride_for_version(dh.version),
                                      slot->attrs_slot, &at);
    if (rc != STFS_OK) {
        file_chain_release_segs(ctx, tseg, tn);
        file_chain_release_segs(ctx, dseg, dn);
        return rc;
    }
    rc = file_cg_precommit(ctx, 4u, &cg_saved, &cg_forced);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &chunk_subj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)chunk_subj.a, 0u, 0u, ctx->obj_scratch, pgot);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &slot->subject, (uint32_t)STFS_META_OBJ_FILE,
                                       (uint64_t)slot->subject.a, 0u, 0u, ws->fhbuf,
                                       (uint32_t)STFS_META_FILEHEAD_BYTES);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    file_cg_precommit_end(ctx, cg_saved, cg_forced);
    stfs_debug_site = "cm-commit";
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        file_chain_release_segs(ctx, tseg, tn);
        file_chain_release_segs(ctx, dseg, dn);
        return rc;
    }
    stfs_debug_site = "cm-committed";
    /* H-27：pending 组内登记本次新分配的 data/table 段供回滚撤销。 */
    if (stfs_meta_cg_pending(ctx) != 0u) {
        if (dn != 0u && dseg[0].count != 0u) {
            (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_EXTENT,
                                        (uint64_t)dseg[0].first, (uint64_t)dseg[0].count, 0u, 0u);
        }
        if (tn != 0u && tseg[0].count != 0u) {
            (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_EXTENT,
                                        (uint64_t)tseg[0].first, (uint64_t)tseg[0].count, 0u, 0u);
        }
    }
    /* 提交成功 ⇒ 旧布局的簇才可释放（NONE 无簇；BLOCK 按旧映射归还）。 */
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK && fh.map_blk != 0u) {
        file_map_release(ctx, fh.map_blk, (uint64_t)fh.block_count);
    } else if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK &&
               fh.first_blk != 0u) {
        /*
         * ★task-236a：PACK 成员的旧数据住在共享 pack 里，**绝不**在本入口自己释放整包
         *   （邻居成员还引用它）—— 唯一出口是 5-α 的撤出后重建（相 A 新包 + 相 B 换引用 /
         *   解散 / 死包 + 5-γ 冷却面归还）；本文件的新头已提交，after_evict 的活成员枚举
         *   会把它当惰性槽跳过。错误如实上浮（此时旧包仍是完整可读的旧快照）。
         */
#if !STFS_FCM_MUT_SKIP_PACK_EVICT
        rc = file_pack_after_evict(volume, &slot->parent, fh.first_blk,
                                   (uint64_t)slot->subject.a);
        if (rc != STFS_OK) {
            return rc;
        }
#endif
    }
    out->status = 0u;
    out->file_size = (uint32_t)size;
    out->chunk_pages = k;
    out->data_clusters = cwr.data_clusters;
    out->table_clusters = tcl;
    out->saved_permille = cwr.saved_permille;
    out->data_bytes = cwr.data_bytes;
    out->table_bytes = cwr.table_bytes;
    out->source_crc32c = cwr.source_crc32c;
    out->verify_pages = pages;
    out->ordered_clusters = (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK)
                                ? fh.block_count : 0u;
    out->data_first_cluster = (uint64_t)data_first;
    out->table_first_cluster = (uint64_t)table_first;
    out->ordered_first_cluster = (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK)
                                     ? (uint64_t)fh.first_blk : 0u;
    out->max_read_clusters = maxc;
    stfs_debug_site = "cm-ok";
    return STFS_OK;
}

/* 压缩移交所需单块连续工作区的方案（task-240 236b-05）。
 * 「六段多长」这件事只在这里算（chunk_write 的尺寸函数是唯一实现点）：05 的 compress_handoff 与
 * 驱动/测试都照 plan 切分 —— 不另抄一遍公式（抄了迟早两边漂）。 */
stfs_status_t stfs_meta_compress_work_plan(uint64_t file_size, uint32_t chunk_pages,
                                           stfs_meta_compress_work_plan_t *out)
{
    uint32_t k = chunk_pages;
    uint64_t src, data, table, scr, page, lz4, total;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (k == 0u) {
        k = 4u;
    }
    if (k != 1u && k != 2u && k != 4u && k != 8u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (file_size == 0u || file_size > 0xFFFFFFFFull) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    src = (file_size + 7ull) & ~7ull;
    data = ((uint64_t)stfs_cw_data_bytes_max((uint32_t)file_size) + 7ull) & ~7ull;
    table = ((uint64_t)stfs_cw_table_bytes_needed((uint32_t)file_size, k) + 7ull) & ~7ull;
    scr = ((uint64_t)STFS_CW_SCRATCH_BYTES + 7ull) & ~7ull;
    page = ((uint64_t)STFS_CW_PAGE_BYTES + 7ull) & ~7ull;
    lz4 = ((uint64_t)STFS_LZ4_WORKSPACE_BYTES + 7ull) & ~7ull;
    total = src + data + table + scr + page + lz4;
    if (total > 0xFFFFFFFFull) {
        return STFS_ERR_NO_SPACE;
    }
    out->src_bytes = (uint32_t)src;
    out->data_bytes = (uint32_t)data;
    out->table_bytes = (uint32_t)table;
    out->scratch_bytes = (uint32_t)scr;
    out->page_bytes = (uint32_t)page;
    out->lz4_bytes = (uint32_t)lz4;
    out->total_bytes = (uint32_t)total;
    return STFS_OK;
}

stfs_status_t stfs_meta_file_compress_handoff(stfs_handle_t volume, stfs_handle_t file,
                                              const stfs_meta_compress_req_t *req,
                                              const stfs_meta_compress_io_t *io,
                                              stfs_meta_compress_result_t *out)
{
    stfs_meta_context_t *work_ctx;
    file_compress_work_t *ws;
    uint32_t mark;
    stfs_status_t result;

    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (out != NULL) { memset(out, 0, sizeof(*out)); out->struct_size = (uint32_t)sizeof(*out); }
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (file_compress_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) { return STFS_ERR_BUFFER_TOO_SMALL; }
    result = file_compress_handoff_impl(volume, file, req, io, out, ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
    return result;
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
    stfs_st_dbg_op = 2;   /* 本函数 = block-fill */
    uint32_t arena = 0u;
    stfs_status_t rc = STFS_OK;
    uint64_t wend = write_off + write_len;
    uint64_t pos = 0u;

    /*
     * ★ 2026-11-13（Lead 裁定）：把「512 B 一段一段 patch」合成「**一次整簇写**」。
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
        mark = stfs_meta_ctx_i(ctx)->work_used;
        asmb = (uint8_t *)stfs_meta_work_acquire(ctx,
                                                 (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + used);
        if (asmb == NULL) {
            stfs_meta_ctx_i(ctx)->work_used = mark;   /* 申请失败也要恢复：不让工作区位置漂移 */
        } else {
            arena = 1u;
            /* 块头也放进同一笔写（Lead 2026-11-13 第二处）：范围 [0, HEAD+used) ⇒ 30 只做一次整簇 RMW。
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
            /*
             * ★2026-12-14（判据③ 写放大双轨：COW 拷贝侧的读合并）：**能一次读完就一次读完**。
             *
             * 改前：本支路（"块内这一段来自旧内容"）恒按 512 B 一段拷，哪怕 `arena` 已经有一个
             *   `HEAD+used` 的组装缓冲可用 ⇒ 一个 4,088 B 的整块要发 **8 次** `file_reader_read`，
             *   每次一笔整簇设备读。整链重排（覆盖写）下这就是每块 8 读：实测「4 KiB 覆盖进
             *   8 MiB 文件」= 2,048 块 ⇒ 16,604 次读 / 67.9 MB（**8.1×** 文件大小的读放大）。
             * 改后：`arena` 路径直接把旧内容读进**组装缓冲的最终位置**（不再中转 512 B 栈数组、
             *   不再多一次 memcpy），上限抬到本块剩余量 `used - pos` ⇒ 每块 **1 次**读。
             * 回退：`arena == 0`（工作区拿不到 / 块头缺失）时**逐字保持**原 512 B 分段路径
             *   —— 连 `limit` 的取值顺序都不变，这就是"不改变语义"的证明形状。
             * 崩溃语义：本支路只影响"从哪里读旧字节"，写仍然是**同一笔** [块头][整块数据]；
             *   读合并不会让任何新字节提前落盘（写点、写序、写内容三者均不变）。
             */
            /* 合并条件 = 开关开 **且** 组装缓冲在手；否则 `cbuf` 指回 512 B 栈数组、
             * `span_cap` 取 `sizeof(chunk)` ⇒ 与改前逐字同一条路径（回退证明的形状）。 */
            uint32_t merge = 0u;
            uint8_t *cbuf;
            uint64_t span_cap;
            uint64_t limit;

#if STFS_META_FILL_READ_MERGE
            merge = (arena != 0u) ? 1u : 0u;
#endif
            cbuf = (merge != 0u)
                       ? (asmb + (size_t)STFS_META_FILE_BLOCKHEAD_BYTES + (size_t)pos)
                       : chunk;
            span_cap = (merge != 0u) ? (uint64_t)(used - pos) : (uint64_t)sizeof(chunk);
            limit = (foff < write_off) ? (write_off - foff) : (uint64_t)(used - pos);
            if (limit > (uint64_t)(used - pos)) {
                limit = (uint64_t)(used - pos);
            }
            if (limit > span_cap) {
                limit = span_cap;
            }
            take = (uint32_t)limit;
            if (take == 0u) {
                /* 不前进就等于死循环 ⇒ 宁可如实报错（守卫保留，只是改成走统一出口） */
                rc = STFS_CORRUPT_CODE();
                goto done;
            }
            if (foff >= old_size) {
                memset(cbuf, 0, (size_t)take);   /* 空洞补 0（写明语义） */
            } else {
                uint32_t got_old = take;
                if ((uint64_t)got_old > old_size - foff) {
                    got_old = (uint32_t)(old_size - foff);
                }
                rc = file_reader_read(rd, foff, got_old, cbuf);
                if (rc != STFS_OK) {
                    goto done;
                }
                if (got_old < take) {
                    memset(cbuf + got_old, 0, (size_t)(take - got_old));
                }
            }
            if (merge == 0u) {
                /* 回退形状（逐字同改前）：有组装缓冲就搬到缓冲里，没有就逐段写设备。 */
                if (arena != 0u) {
                    memcpy(asmb + (size_t)STFS_META_FILE_BLOCKHEAD_BYTES + (size_t)pos, cbuf,
                           (size_t)take);
                } else {
                    rc = file_block_io(ctx, cluster,
                                       STFS_META_FILE_BLOCKHEAD_BYTES + (uint32_t)pos, take, NULL,
                                       cbuf, 0u);
                }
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
        stfs_meta_ctx_i(ctx)->work_used = mark;   /* 异常安全：所有出口（成功/失败/守卫）都恢复工作区 */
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

/**
 * 纯追加快路。`*out_applied == 0` ⇒ **不适用/不可用**，调用方必须原路回退整链重排（语义不变）；
 * `*out_applied == 1` ⇒ 本函数已把"写新块 → 提交 → 释放旧映射块"整条顺序走完，返回值即结果。
 */
/* ==========================================================================
 * ★ W1B Step D · D1a（2026-12-31）：40 两段式 file_write（prepare_begin/data/commit/abort）
 * ==========================================================================
 * token 由调用方（驱动 NonPaged / host 测试）提供，40 不扩 ctx opaque、不引全局表；
 * 状态机 EMPTY -> RESERVED -> DATA_READY -> COMMITTED / ABORTED（失败 => FAILED）。
 * 只有 prepare_data 在锁外执行（仅 token 私有 scratch + 挂载期只读字段 + 30 可重入簇写）；
 * begin/commit/abort 均要求调用方持既有外部串行化（驱动 lib_lock / host 单线程）。
 * D1 形状：纯追加（含尾块 CoW 重建）与等长覆盖（纯覆盖、新尺寸==旧尺寸）。其余回退旧写。
 * ========================================================================== */
#define STFS_META_PREP_TOKEN_MAGIC   0x5354505250303031ull  /* "STPRP001" */
#define STFS_META_PREP_TOKEN_VERSION 1u
#define STFS_META_PREP_MAX_BYTES     (1024u * 1024u)
#define STFS_META_PREP_MAX_BLOCKS    260u
#define STFS_META_PREP_MAX_RUNS      64u
#define STFS_META_PREP_SCRATCH_CLUSTER 4096u
/* H-262：prepare_data 连续满块批量写（staging 追加在 token 结构之后；不改 ktbl/ABI）。
 * 正常 WP=0 append_fast 用 128KiB 批写（~9 次设备写/MiB）；prep 逐簇 258 次 4KiB 写是吞吐减半主因。 */
#define STFS_META_PREP_BATCH_CLUSTERS 32u
#define STFS_META_PREP_BATCH_BYTES (STFS_META_PREP_BATCH_CLUSTERS * STFS_META_PREP_SCRATCH_CLUSTER)
#define STFS_META_PREP_ST_EMPTY      0u
#define STFS_META_PREP_ST_RESERVED   1u
#define STFS_META_PREP_ST_DATA_READY 2u
#define STFS_META_PREP_ST_FAILED     3u
#define STFS_META_PREP_ST_COMMITTED  4u
#define STFS_META_PREP_ST_ABORTED    5u
#define STFS_META_PREP_KIND_APPEND    1u
#define STFS_META_PREP_KIND_OVERWRITE 2u
#define STFS_META_PREP_NOTE_PAGES     8u   /* P1-1：prep 写尾内容捷径快照最多 8 个 4K 对齐页（32KiB） */

typedef struct stfs_meta_prep_token {
    uint64_t magic;
    uint32_t version;
    uint32_t state;
    uint32_t kind;
    uint32_t flags;
    stfs_handle_t volume;
    stfs_handle_t file_handle;
    uint64_t mount_seq;
    uint64_t txn_id;
    uint64_t cache_epoch;
    uint64_t generation;
    uint32_t attrs_slot;
    uint32_t token_bytes;   /* H-262：调用方提供的 token 字节数（staging = token + sizeof(token)） */
    uint32_t reserved0;
    stfs_subject_t subject;
    stfs_subject_t parent;
    stfs_subject_t chunk_subj;
    uint64_t old_size;
    uint64_t new_size;
    uint64_t write_off;
    uint64_t write_len;
    uint64_t old_tail_cluster;
    uint64_t first_blk;
    uint64_t map_blk;
    uint32_t map_version;
    uint32_t block_count;
    uint32_t block_kind;
    uint32_t fh_flags;
    uint32_t old_blocks;
    uint32_t b0;
    uint32_t b1;
    uint32_t cap;
    uint32_t cluster_size;
    uint32_t payload_bytes;
    uint32_t nblocks;
    uint32_t n_runs;
    uint32_t lused;
    uint32_t fill;
    uint32_t n_after;
    uint32_t tail_replace;
    uint64_t old_clusters[STFS_META_PREP_MAX_BLOCKS];
    struct { uint64_t first; uint32_t count; uint32_t reserved; } runs[STFS_META_PREP_MAX_RUNS];
    /* P1-1：prepare_data 捕获的写数据前 8 个对齐页快照；commit 成功分支用于 ZERO/ALIAS 内容捷径学习
     *   （prepare_data 之后调用方缓冲可能失效，故存 token；上限见 STFS_META_PREP_NOTE_PAGES）。 */
    uint64_t note_off;
    uint32_t note_len;
    uint32_t note_valid;
    _Alignas(8) uint8_t note_data[STFS_META_PREP_NOTE_PAGES * 4096u];
    _Alignas(8) uint8_t scratch[2u * STFS_META_PREP_SCRATCH_CLUSTER];
} stfs_meta_prep_token_t;

typedef struct stfs_meta_file_prep {
    stfs_meta_prep_token_t *tok;
    uint32_t ext_loaded;
    uint32_t released_upto;
} stfs_meta_file_prep_t;

STFS_STATIC_ASSERT(sizeof(stfs_meta_prep_token_t) + STFS_META_PREP_BATCH_BYTES <= 262144u,
                   "prep token + 批量 staging 必须 <= 驱动 PrepApply 的 262144 B 上限");
STFS_STATIC_ASSERT(sizeof(stfs_meta_prep_token_t) <= 163840u,
                   "prep token 上限（H-262：结构 ~12 KiB + 128 KiB staging）");

static stfs_status_t prep_load_ext(stfs_meta_context_t *ctx, file_extent_log_t *log,
                                   stfs_meta_file_prep_t *prep)
{
    stfs_meta_prep_token_t *t = prep->tok;
    uint32_t i;
    for (i = 0u; i < t->n_runs; i++) {
        if (file_extent_log_add(log, t->runs[i].first, t->runs[i].count) == 0) {
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        prep->ext_loaded = i + 1u;
    }
    (void)ctx;
    return STFS_OK;
}

static stfs_status_t prep_load_ext_checked(stfs_meta_context_t *ctx, file_extent_log_t *log,
                                         stfs_meta_file_prep_t *prep, uint32_t want,
                                         uint32_t *out_nseg, uint32_t *out_got)
{
    uint32_t have = 0u;
    uint32_t ri;
    uint32_t nseg;
    stfs_status_t rc;

    if (prep == NULL || out_nseg == NULL || out_got == NULL) { return STFS_ERR_INVALID_ARG; }
    nseg = prep->tok->n_runs;
    rc = prep_load_ext(ctx, log, prep);
    if (rc != STFS_OK) { return rc; }
    for (ri = 0u; ri < prep->tok->n_runs; ri++) { have += prep->tok->runs[ri].count; }
    if (have != want || (want > 0u && nseg == 0u)) { return STFS_ERR_CORRUPT; }
    *out_nseg = nseg;
    *out_got = want;
    return STFS_OK;
}

static void prep_mark_release(stfs_meta_file_prep_t *prep)
{
    if (prep != NULL && prep->ext_loaded > prep->released_upto) {
        prep->released_upto = prep->ext_loaded;
    }
}

static void prep_consume_unwritten(stfs_meta_context_t *ctx, const stfs_meta_prep_token_t *t)
{
    uint32_t i;
    for (i = 0u; i < t->n_runs; i++) {
        (void)stfs_st_unwritten_consume_range(ctx->storage_handle, t->runs[i].first, t->runs[i].count);
    }
}

static void prep_release_runs(stfs_meta_context_t *ctx, stfs_meta_prep_token_t *t, uint32_t from)
{
    uint32_t i;
    for (i = from; i < t->n_runs; i++) {
        uint32_t c = t->runs[i].count;
        if (c == 0u) { continue; }
        if (stfs_meta_object_free(ctx, t->runs[i].first, c) != STFS_OK) {
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += c;
        }
    }
    prep_consume_unwritten(ctx, t);
}

static stfs_cluster_t prep_cluster_at(const stfs_meta_prep_token_t *t, uint32_t idx)
{
    uint32_t i;
    for (i = 0u; i < t->n_runs; i++) {
        if (idx < t->runs[i].count) {
            return (stfs_cluster_t)(t->runs[i].first + (uint64_t)idx);
        }
        idx -= t->runs[i].count;
    }
    return (stfs_cluster_t)STFS_CLUSTER_NONE;
}

typedef struct file_append_fast_params_t {
    stfs_handle_t volume;
    stfs_meta_handle_slot_t *slot;
    uint64_t new_size;
    uint64_t old_size;
    uint64_t write_off;
    const uint8_t *write_base;
    uint64_t write_len;
    const stfs_meta_file_head_t *old_head;
    uint8_t *pbuf;
    uint32_t plen;
    const stfs_meta_dir_head_t *dh;
    const stfs_subject_t *chunk_subj;
    stfs_file_attrs_t *at;
    uint32_t hole_mode;
    uint32_t *out_applied;
    stfs_meta_file_prep_t *prep;
} file_append_fast_params_t;

typedef struct file_append_fast_work {
    /* 2026-12-21（未预分配追加快路 7F 定因）：大数组全部在工作区（内核栈帧 552 B 档）。
     * ★2026-12-21 二改（拆 256 段内存墙）：旧段表/新段表的 256 段定长数组整体删除 ——
     *   旧映射用流式游标读、新映射用流式发射器写、增量簇用段日志记（段数不再有固定上限）。 */
    uint8_t fhbuf[STFS_META_FILEHEAD_BYTES];
    uint8_t bhdr[STFS_META_FILE_BLOCKHEAD_BYTES];
    uint8_t vbh[STFS_META_FILE_BLOCKHEAD_BYTES];
    uint8_t heads[FILE_IO_BATCH_MAX * STFS_META_FILE_BLOCKHEAD_BYTES];
    stfs_subject_t acc[8];
    stfs_st_io_result_t res;
    stfs_st_io_result_t bres;
    file_extent_log_t ext;
    file_extent_cursor_t ec;
    file_map_emit_t em;
    file_map_stream_t st;
    /* task-17①c-2：旧链校验与旧段收集同一遍（收集进工作区块序段日志；随后发射新映射分片
     * 只从内存日志取段，不再重读旧映射链）。工作区由 wrapper 统一恢复。 */
    file_chain_seg_log_t old_log;
    file_chain_seg_cursor_t old_cur;
    /* task-17①c-2 栈帧门禁（H-37/H-38 同款）：旧链扫描/发射挂起状态移入工作区（不占内核栈）。 */
    uint32_t direct_emit;
    uint32_t have_pend;
    stfs_cluster_t pend_f;
    uint32_t pend_l;
    stfs_cluster_t scan_f;
    uint32_t scan_l;
    uint32_t scan_has;
    uint32_t prep_tail_replace;
    uint32_t old_blocks;
    uint32_t old_runs;
    stfs_cluster_t last_first;
    uint32_t last_len;
    uint32_t last_partial;
    uint32_t lused;
    uint32_t space;
    uint32_t tail_hole;
    uint32_t tail_mat;
    uint32_t fill;
    uint32_t n_new;
    uint32_t ndata_new;
    uint32_t total_clusters;
    uint32_t nseg;
    uint32_t got;
    uint32_t have_last_new_data;
    uint32_t map_changed;
    uint32_t tail_hdr_touched;
    stfs_cluster_t tail_new_cluster;
    stfs_cluster_t new_map;
    stfs_cluster_t last_cluster;
    stfs_cluster_t last_new_data_cluster;
    file_append_fast_params_t p;
} file_append_fast_work_t;

static stfs_status_t file_append_fast_impl(file_append_fast_work_t *ws);

static stfs_status_t file_append_fast(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                      uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                      const uint8_t *write_base, uint64_t write_len,
                                      const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                      uint32_t plen, const stfs_meta_dir_head_t *dh,
                                      const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at,
                                      uint32_t hole_mode, uint32_t *out_applied,
                                       stfs_meta_file_prep_t *prep)
{
    stfs_meta_context_t *work_ctx;
    file_append_fast_work_t *ws;
    uint32_t mark;
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (file_append_fast_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    /* bu final hot-stack: params live in work arena (impl takes only ws). */
    ws->p.volume = volume;
    ws->p.slot = slot;
    ws->p.new_size = new_size;
    ws->p.old_size = old_size;
    ws->p.write_off = write_off;
    ws->p.write_base = write_base;
    ws->p.write_len = write_len;
    ws->p.old_head = old_head;
    ws->p.pbuf = pbuf;
    ws->p.plen = plen;
    ws->p.dh = dh;
    ws->p.chunk_subj = chunk_subj;
    ws->p.at = at;
    ws->p.hole_mode = hole_mode;
    ws->p.out_applied = out_applied;
    ws->p.prep = prep;
#ifdef STFS_DBG_IO_BANDS
    { extern unsigned long long g_stfs_dbg_reads; g_stfs_dbg_fast_before = g_stfs_dbg_reads; }
#endif
    result = file_append_fast_impl(ws);
#ifdef STFS_DBG_IO_BANDS
    { extern unsigned long long g_stfs_dbg_reads; g_stfs_dbg_fastwin_reads += (g_stfs_dbg_reads - g_stfs_dbg_fast_before); }
#endif
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
    return result;
}

/*
 * 纯追加快路（★2026-12-21：同时接管 PRESERVE / CREATE 两档稀疏追加，不再每笔整链重排）：
 *   · NONE      ：普通追加；写到的块全部实体化；
 *   · PRESERVE  ：稀疏文件追加（旧映射有洞）；旧洞原样保留，写到的块仍是数据；末块若是洞且被写进 ⇒ 实体化；
 *   · CREATE    ：稀疏主动写零；写区间内全零的新块按洞记账（不分配），非零块分配；
 *                 末块为洞且填入零 ⇒ 仍是洞（不分配）。
 * 写/读放大 = O(本次写涉及的块 + 映射分片数)，不随文件已有长度增长。
 * 触发判据（不满足 ⇒ *out_applied=0，调用方原路回退整链重排）：
 *   · 纯追加（write_off == old_size、new_size == old_size + write_len）；
 *   · 旧头 v2 + 独立簇块链（first_blk != 0；洞居首时 first_blk == STFS_CLUSTER_NONE 也接受）；
 *   · 旧映射经整链流式校验（首段同头 / Σ段长==block_count / 邻接最简 / 洞⇔SPARSE 同口）。
 * 顺序纪律（与旧实现相同，理由见各段注释）：新块先写（无人引用）→ 新映射链发射 → 写后回读末块 →
 *   （apply=1）就地补旧末块 → 同事务提交属性记录 + 新文件头（map_changed 时）→ 提交成功后才释放旧映射链。
 * 失败：restore 旧末块块头（仅非洞末块会被就地改写）+ abort 新映射链 + 归还段日志里的全部新簇。
 */
static stfs_status_t file_append_fast_impl(file_append_fast_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(ws->p.volume);
    uint32_t cap = file_block_cap(ctx);
    uint64_t rest;
    uint64_t n_new64;

    const uint32_t sporadic_create = (ws->p.hole_mode == (uint32_t)FILE_HOLE_CREATE) ? 1u : 0u;

    const uint8_t *new_payload = NULL;
    uint32_t new_payload_len = 0u;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t *acc = ws->acc;
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint32_t i;
    uint32_t cg_saved = 0u, cg_forced = 0u;
    stfs_status_t rc;

    *ws->p.out_applied = 0u;
    file_map_emit_init(&ws->em, ctx);
    file_extent_log_init(&ws->ext, ctx);
    file_chain_seg_log_init(&ws->old_log, ctx);
    /* H-275：工作区帧不保证为零（由上一帧残留）。本帧此前只初始化了 em/ext/old_log/扫描
     *   游标，其余状态标量全靠“工作区恰好是零”；帧基址一变（例：write_work 增 16B 使
     *   嵌套帧整体后移）就会读到旧垃圾。实测 tail_mat 非零会把普通数据尾误当“洞末块
     *   实体化”：新映射首段被写成 [HOLE, len-1]，下一笔 append 的 map-load 判首段
     *   与 first_blk 不符 ⇒ 全量 PE 第三段稳定 CORRUPT(-6)。这里显式清零**全部**
     *   状态字段（不动调用方已填好的 ws->p 与输出缓冲），不再依赖任何残留值。 */
    ws->direct_emit = 0u;
    ws->have_pend = 0u;
    ws->pend_f = 0u;
    ws->pend_l = 0u;
    ws->scan_f = 0u;
    ws->scan_l = 0u;
    ws->scan_has = 0u;
    ws->prep_tail_replace = 0u;
    ws->old_blocks = 0u;
    ws->old_runs = 0u;
    ws->last_first = 0u;
    ws->last_len = 0u;
    ws->last_partial = 0u;
    ws->lused = 0u;
    ws->space = 0u;
    ws->tail_hole = 0u;
    ws->tail_mat = 0u;
    ws->fill = 0u;
    ws->n_new = 0u;
    ws->ndata_new = 0u;
    ws->total_clusters = 0u;
    ws->nseg = 0u;
    ws->got = 0u;
    ws->have_last_new_data = 0u;
    ws->map_changed = 0u;
    ws->tail_hdr_touched = 0u;
    ws->tail_new_cluster = 0u;
    ws->new_map = 0u;
    ws->last_cluster = 0u;
    ws->last_new_data_cluster = 0u;

    /* ---- 触发判据（设计条 1）----------------------------------------------------- */
    if (ws->p.write_len == 0u || ws->p.write_off != ws->p.old_size || ws->p.write_len > (UINT64_MAX - ws->p.old_size) ||
        ws->p.new_size != (ws->p.old_size + ws->p.write_len) || cap == 0u || ws->p.old_head->block_kind != 1u ||
        ws->p.old_head->first_blk == 0u || ws->p.old_head->block_count == 0u ||
        file_head_is_v2(ws->p.old_head) == 0u ||
        /* 2026-12-30（复审 P1#3）：快照/COW 克隆正持有旧版本时，追加快路会原地改写
         * 旧末块块头 used/LAST（冻结契约破坏+崩溃窗口）⇒ 整类退回整链重排 CoW。 */
        stfs_meta_has_snapshots(ctx) != 0u || stfs_meta_refcount_enabled(ctx) != 0u) {
        return STFS_OK;
    }
    ws->old_blocks = ws->p.old_head->block_count;
    {
        uint32_t old_part = (uint32_t)(ws->p.old_size % (uint64_t)cap);

        /* ws->map_changed 是否可提前确定：块对齐或写长超过尾块名义余量 ⇒ 必有新块 ⇒ 必重发映射。
         * 此时可把旧段直接推进发射器（真正 verify+emit 同一遍）；只有“小追加且可能落在尾块
         * 内”的歧义档需要先把旧段收进内存段日志、尾块判定后再决定是否发射。 */
        ws->direct_emit = (old_part == 0u ||
                       ws->p.write_len > (uint64_t)(cap - old_part)) ? 1u : 0u;
    }
    /* ---- 旧映射：整链流式校验（不整表入内存）-------------------------------------- */
    stfs_debug_site = "map-load";
    stfs_debug_append_mn = 0u;
    stfs_debug_append_nnew = 0u;
    stfs_debug_append_nseg = 0u;
    stfs_debug_append_nn = 0u;
    stfs_debug_append_applied = 0u;
    /* task-17①c-2：旧链校验 + 旧段收集同一遍（file_map_emit_old_scan_next 补齐首段同头、
     * 相邻不可再并、Σ段长==block_count、洞⇔SPARSE）；收集进内存段日志后，后面发射新
     * 映射分片只从 old_log 取段，不再重读旧映射链。坏图在任何新写前返回 CORRUPT（旧图/
     * 旧数据未动；无新分片可回收）。 */
    file_map_emit_init(&ws->em, ctx);
    file_map_emit_old_scan_init(&ws->em, ws->p.old_head, &ws->st);
    for (;;) {

        rc = file_map_emit_old_scan_next(&ws->em, &ws->st, &ws->scan_f, &ws->scan_l, &ws->scan_has);
        if (rc != STFS_OK) {
            if (ws->direct_emit != 0u) { file_map_emit_abort(&ws->em, 0u); }
            if (rc == STFS_ERR_NO_SPACE || rc == STFS_ERR_BUFFER_TOO_SMALL) { return STFS_OK; }
            *ws->p.out_applied = 1u;       /* 旧图损坏：如实上浮，禁止换路重写 */
            return rc;
        }
        if (ws->scan_has == 0u) { break; }
        if (ws->direct_emit != 0u) {
            /* 真正单趟：旧段（除最后一段，等 ws->tail_mat 判定后处理）直接推进发射器。 */
            if (ws->have_pend != 0u) {
                rc = file_map_emit_push(&ws->em, ws->pend_f, ws->pend_l);
                if (rc != STFS_OK) {
                    file_map_emit_abort(&ws->em, 0u);
                    if (rc == STFS_ERR_NO_SPACE || rc == STFS_ERR_BUFFER_TOO_SMALL) { return STFS_OK; }
                    *ws->p.out_applied = 1u;
                    return rc;
                }
            }
            ws->pend_f = ws->scan_f; ws->pend_l = ws->scan_l; ws->have_pend = 1u;
        } else if (file_chain_seg_log_push(&ws->old_log, ws->scan_f, ws->scan_l) == 0u) {
            return STFS_OK;                /* 收集缓冲不足 ⇒ 良性退让整链重排（旧图未动） */
        }
    }
    if (ws->em.old_runs == 0u) {
        if (ws->direct_emit != 0u) { file_map_emit_abort(&ws->em, 0u); }
        return STFS_OK;
    }
    ws->old_runs = (ws->em.old_runs > 0xffffffffu) ? 0xffffffffu : (uint32_t)ws->em.old_runs;
    if (ws->direct_emit != 0u) {
        ws->last_first = ws->pend_f;
        ws->last_len = ws->pend_l;
    } else {
        ws->last_first = ws->em.old_pf;
        ws->last_len = ws->em.old_pl;
    }
    stfs_debug_append_mn = (unsigned)ws->old_runs;
    ws->last_partial = ((ws->p.old_size % (uint64_t)cap) != 0u) ? 1u : 0u;
    ws->prep_tail_replace = (ws->p.prep != NULL && ws->last_partial != 0u) ? 1u : 0u;
    ws->tail_hole = file_run_is_hole(ws->last_first);
    if (ws->p.prep != NULL && ws->tail_hole != 0u) {
        return STFS_OK;   /* D1 prep 不支持稀疏文件的洞段 */
    }
    if (ws->tail_hole != 0u) {
        ws->lused = (ws->last_partial != 0u) ? (uint32_t)(ws->p.old_size % (uint64_t)cap) : cap;
    } else {
        ws->last_cluster = ws->last_first + (stfs_cluster_t)(ws->last_len - 1u);
        if (file_cluster_ok(ctx, ws->last_cluster) == 0u) { rc = STFS_OK; goto append_abort; }
        rc = file_block_read_hdr(ctx, ws->last_cluster, FILE_BH_V2, NULL, &ws->lused, NULL);
        if (rc != STFS_OK || ws->lused > cap) { rc = STFS_OK; goto append_abort; }
        /* 旧末块块头 used 必须与属性记录的 EOF 余数一致（D-root 截断/同块扩后可能留下
         * 陈旧 ws->lused）；不一致 ⇒ 不猜偏移，回退整链重排重建块头。 */
        if (ws->lused != (ws->last_partial != 0u ? (uint32_t)(ws->p.old_size % (uint64_t)cap) : cap)) {
            rc = STFS_OK; goto append_abort;
        }
    }
    ws->space = cap - ws->lused;
    ws->fill = (ws->p.write_len < (uint64_t)ws->space) ? (uint32_t)ws->p.write_len : ws->space;
    rest = ws->p.write_len - (uint64_t)ws->fill;
    n_new64 = (rest == 0u)
                  ? 0u
                  : (rest / (uint64_t)cap + ((rest % (uint64_t)cap) != 0u ? 1u : 0u));
    if (n_new64 > (uint64_t)UINT32_MAX ||
        (uint64_t)ws->old_blocks + n_new64 > (uint64_t)UINT32_MAX) {
        rc = STFS_OK; goto append_abort; /* 计数域装不下 ⇒ 回退（由重排如实拒） */
    }
    ws->n_new = (uint32_t)n_new64;
    stfs_debug_append_nnew = (unsigned)ws->n_new;
    /* 末块是洞且被写进（非块对齐的旧 EOF 落在洞块内）：PRESERVE/NONE 必实体化；
     * CREATE 下填入字节全零则仍是洞（不分配）。 */
    if (ws->tail_hole != 0u && ws->last_partial != 0u) {
        if (!(sporadic_create != 0u && file_buf_all_zero(ws->p.write_base, ws->fill) != 0u)) {
            ws->tail_mat = 1u;
        }
    }
    ws->ndata_new = ws->n_new;
    if (sporadic_create != 0u) {
        ws->ndata_new = 0u;
        for (i = 0u; i < ws->n_new; i++) {
            uint64_t off_in_write = (uint64_t)ws->fill + (uint64_t)i * (uint64_t)cap;
            uint32_t used = (ws->p.write_len - off_in_write > (uint64_t)cap)
                                ? cap : (uint32_t)(ws->p.write_len - off_in_write);
            if (file_buf_all_zero(ws->p.write_base + (size_t)off_in_write, used) == 0u) {
                ws->ndata_new += 1u;
            }
        }
    }
    ws->total_clusters = ws->ndata_new + ((ws->tail_mat != 0u) ? 1u : 0u);
    if (ws->p.prep != NULL) {
        ws->total_clusters = ws->n_new + ws->prep_tail_replace;
        rc = prep_load_ext_checked(ctx, &ws->ext, ws->p.prep, ws->total_clusters, &ws->nseg, &ws->got);
        if (rc != STFS_OK) { goto append_abort; }
    } else if (ws->total_clusters > 0u) {
        stfs_debug_site = "alloc-blocks";
        rc = file_alloc_blocks_log(ctx, ws->total_clusters, &ws->ext, &ws->nseg, &ws->got);
        if (rc != STFS_OK) {
            *ws->p.out_applied = 1u;   /* 真失败（多为 NO_SPACE）：重排只会申请更多，如实上浮 */
            goto append_abort;         /* 直发档已写出的旧段分片一并归还 */
        }
        stfs_debug_append_nseg = (unsigned)ws->nseg;
        if (ws->got != ws->total_clusters || ws->nseg == 0u) {
            rc = STFS_ERR_NO_SPACE;
            *ws->p.out_applied = 1u;
            goto append_abort;
        }
    }
    file_extent_cursor_init(&ws->ec, &ws->ext);
    if (ws->tail_mat != 0u || ws->prep_tail_replace != 0u) {
        if (file_extent_cursor_take(&ws->ec, &ws->tail_new_cluster) == 0u) {
            rc = STFS_ERR_CORRUPT;
            goto append_abort;
        }
    }

    /* ---- ① 新块先写（**无人引用**；同段连续整块 ⇒ 批量写）----------------------- */
    if (ws->p.prep == NULL && ws->n_new > 0u) {
        uint32_t clu_bytes = ctx->payload_bytes + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
        uint32_t maxb = 0u;

        if (ctx->io_scratch != NULL && clu_bytes != 0u) {
            maxb = (uint32_t)((uint64_t)ctx->io_scratch_bytes / (uint64_t)clu_bytes);
            {
                uint32_t by_budget = (ctx->io_batch_bytes != 0u && ctx->payload_bytes != 0u)
                                         ? (ctx->io_batch_bytes / ctx->payload_bytes) : 8u;
                if (by_budget < 1u) { by_budget = 1u; }
                if (by_budget < maxb) { maxb = by_budget; }
            }
            if (maxb > FILE_IO_BATCH_MAX) { maxb = FILE_IO_BATCH_MAX; }
        }
        i = 0u;
        while (i < ws->n_new) {
            uint64_t off_in_write = (uint64_t)ws->fill + (uint64_t)i * (uint64_t)cap;
            uint32_t used = (ws->p.write_len - off_in_write > (uint64_t)cap)
                                ? cap : (uint32_t)(ws->p.write_len - off_in_write);
            uint32_t is_hole = 0u;
            stfs_cluster_t cur = 0u;

            if (sporadic_create != 0u &&
                file_buf_all_zero(ws->p.write_base + (size_t)off_in_write, used) != 0u) {
                is_hole = 1u;
            }
            if (is_hole != 0u) { i += 1u; continue; }
            if (file_extent_cursor_take(&ws->ec, &cur) == 0u) {
                rc = STFS_ERR_CORRUPT;
                goto append_abort;
            }
            if (used == cap && maxb >= 2u) {
                uint32_t chunk = 1u;
                uint32_t t;

                while (i + chunk < ws->n_new && chunk < maxb &&
                       (uint64_t)ws->ec.rem >= (uint64_t)chunk) {
                    uint64_t off2 = (uint64_t)ws->fill + (uint64_t)(i + chunk) * (uint64_t)cap;
                    uint64_t rem2 = ws->p.write_len - off2;
                    uint32_t u2 = (rem2 > (uint64_t)cap) ? cap : (uint32_t)rem2;
                    if (u2 != cap) { break; }
                    if (sporadic_create != 0u &&
                        file_buf_all_zero(ws->p.write_base + (size_t)off2, u2) != 0u) { break; }
                    chunk += 1u;
                }
                if (chunk >= 2u) {
                    for (t = 0u; t < chunk; t++) {
                        file_blockhead_put(ws->heads + (size_t)t * STFS_META_FILE_BLOCKHEAD_BYTES,
                                           FILE_BH_V2, 0u, cap,
                                           ((i + t + 1u) == ws->n_new)
                                               ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                    }
                    memset(&ws->bres, 0, sizeof(ws->bres));
                    ws->bres.struct_size = (uint32_t)sizeof(ws->bres);
                    stfs_st_dbg_op = 1;
                    rc = stfs_st_write_clusters_headed(ctx->storage_handle, cur, chunk,
                                                       ws->heads,
                                                       (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                       ws->p.write_base + (size_t)off_in_write,
                                                       cap, ctx->io_scratch, ctx->io_scratch_bytes,
                                                       (uint32_t)STFS_ST_PURPOSE_NORMAL, &ws->bres);
                    if (rc == STFS_OK) {
                        uint32_t t2;
                        for (t2 = 1u; t2 < chunk; t2++) {
                            stfs_cluster_t tmpc = 0u;
                            if (file_extent_cursor_take(&ws->ec, &tmpc) == 0u) {
                                rc = STFS_ERR_CORRUPT;
                                goto append_abort;
                            }
                        }
                        ws->last_new_data_cluster = cur + (stfs_cluster_t)(chunk - 1u);
                        ws->have_last_new_data = 1u;
                        i += chunk;
                        continue;
                    }
                    rc = STFS_OK;   /* 批写失败 ⇒ 本块走单写（若底层真错，单写如实报） */
                }
            }
            file_blockhead_put(ws->bhdr, FILE_BH_V2, 0u, used,
                               ((i + 1u) == ws->n_new)
                                   ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
            memset(&ws->res, 0, sizeof(ws->res));
            ws->res.struct_size = (uint32_t)sizeof(ws->res);
            stfs_st_dbg_op = 1;   /* append-fast */
            rc = stfs_st_cluster_write_headed(ctx->storage_handle, cur, ws->bhdr,
                                              (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                              ws->p.write_base + (size_t)off_in_write, used,
                                              (uint32_t)STFS_ST_PURPOSE_NORMAL, &ws->res);
            if (rc != STFS_OK) {
                stfs_debug_site = "bail-write";
                stfs_debug_bail_rc = (int)rc;
                if (rc != STFS_ERR_NO_SPACE && rc != STFS_ERR_BUFFER_TOO_SMALL) {
                    *ws->p.out_applied = 1u;
                } else {
                    rc = STFS_OK;   /* 三分法：资源类退让给整链重排 */
                }
                goto append_abort;
            }
            ws->last_new_data_cluster = cur;
            ws->have_last_new_data = 1u;
            i += 1u;
        }
    }

    /* ---- ② 新映射链（CoW：整链重新发射；流式发射，段数无上限）------------------- */
    ws->map_changed = ((ws->n_new > 0u) || (ws->tail_mat != 0u) || (ws->prep_tail_replace != 0u)) ? 1u : 0u;
    if (ws->map_changed != 0u) {
        uint64_t base_blk = 0u;

        stfs_debug_site = "map-emit";
        if (ws->direct_emit != 0u) {
            /* 直发档：发射器在扫描旧链时已收进除末段外的旧段（真正单趟）；这里补末段。 */
            if (ws->tail_mat != 0u || ws->prep_tail_replace != 0u) {
                if (ws->last_len > 1u) {
                    rc = file_map_emit_push(&ws->em,
                                            (ws->tail_mat != 0u) ? (stfs_cluster_t)STFS_CLUSTER_NONE : ws->last_first,
                                            ws->last_len - 1u);
                    if (rc != STFS_OK) { goto map_fail; }
                }
                rc = file_map_emit_push(&ws->em, ws->tail_new_cluster, 1u);
                if (rc != STFS_OK) { goto map_fail; }
            } else {
                rc = file_map_emit_push(&ws->em, ws->last_first, ws->last_len);
                if (rc != STFS_OK) { goto map_fail; }
            }
        } else {
            file_map_emit_init(&ws->em, ctx);
            file_chain_seg_cursor_init(&ws->old_cur, &ws->old_log);
            for (;;) {
                stfs_cluster_t rf = 0u;
                uint32_t rl = 0u;

                if (file_chain_seg_cursor_next(&ws->old_cur, &rf, &rl) == 0u) { break; }
                if (rl == 0u) { rc = STFS_ERR_CORRUPT; goto map_fail; }
                if ((ws->tail_mat != 0u || ws->prep_tail_replace != 0u) && base_blk + (uint64_t)rl == (uint64_t)ws->old_blocks) {
                    /* 末段最后一块换成新簇：ws->tail_mat=洞实体化；ws->prep_tail_replace=COW 重建尾块（保留前缀块） */
                    if (rl > 1u) {
                        rc = file_map_emit_push(&ws->em,
                                                (ws->tail_mat != 0u) ? (stfs_cluster_t)STFS_CLUSTER_NONE : rf,
                                                rl - 1u);
                        if (rc != STFS_OK) { goto map_fail; }
                    }
                    rc = file_map_emit_push(&ws->em, ws->tail_new_cluster, 1u);
                    if (rc != STFS_OK) { goto map_fail; }
                } else {
                    rc = file_map_emit_push(&ws->em, rf, rl);
                    if (rc != STFS_OK) { goto map_fail; }
                }
                base_blk += (uint64_t)rl;
            }
        }
        file_extent_cursor_init(&ws->ec, &ws->ext);
        if (ws->tail_mat != 0u || ws->prep_tail_replace != 0u) {
            stfs_cluster_t tmpc = 0u;
            if (file_extent_cursor_take(&ws->ec, &tmpc) == 0u) { rc = STFS_ERR_CORRUPT; goto map_fail; }
        }
        for (i = 0u; i < ws->n_new; i++) {
            uint64_t off_in_write = (uint64_t)ws->fill + (uint64_t)i * (uint64_t)cap;
            uint32_t used = (ws->p.write_len - off_in_write > (uint64_t)cap)
                                ? cap : (uint32_t)(ws->p.write_len - off_in_write);

            if (sporadic_create != 0u &&
                file_buf_all_zero(ws->p.write_base + (size_t)off_in_write, used) != 0u) {
                rc = file_map_emit_push(&ws->em, (stfs_cluster_t)STFS_CLUSTER_NONE, 1u);
            } else {
                stfs_cluster_t c = 0u;
                if (file_extent_cursor_take(&ws->ec, &c) == 0u) {
                    rc = STFS_ERR_CORRUPT;
                } else {
                    rc = file_map_emit_push(&ws->em, c, 1u);
                }
            }
            if (rc != STFS_OK) { goto map_fail; }
        }
        g_stfs_dbg_wb_snap = g_stfs_dbg_wb_of(ctx);
        rc = file_map_emit_finish(&ws->em, &ws->new_map);
        g_stfs_dbg_wb_map += g_stfs_dbg_wb_of(ctx) - g_stfs_dbg_wb_snap;
        if (rc != STFS_OK) { goto map_fail; }
        stfs_debug_append_nn = (unsigned)ws->em.total_runs;
#ifdef STFS_META_TRACE_CORRUPT
        (void)fprintf(stderr, "[MAP] fast-append rc=0 ws->nseg=%u nn=%u mblk=%u block_count=%llu\n",
                      (unsigned)ws->nseg, (unsigned)ws->em.total_runs, (unsigned)ws->new_map,
                      (unsigned long long)((uint64_t)ws->old_blocks + (uint64_t)ws->n_new));
#endif
        goto map_done;
map_fail:
        stfs_debug_site = "bail-map-emit";
        stfs_debug_bail_rc = (int)rc;
        file_map_emit_abort(&ws->em, 0u);
        file_extent_log_release_all(&ws->ext);
        if (rc == STFS_OK || rc == STFS_ERR_NO_SPACE || rc == STFS_ERR_BUFFER_TOO_SMALL) {
            return STFS_OK;   /* 三分法：良性/资源类退让给整链重排 */
        }
        /* 非资源错误（如 emit_finish/map 发射返回 CORRUPT/IO 错）：已回收新分片与
         * 新数据簇，如实上浮且 applied=1，不进 fallback。 */
        *ws->p.out_applied = 1u;
        return rc;
map_done:
        ;
    }

    /* ---- ②b 写后计数校验（K1B）：末个新数据块真的可读 ---------------------------- */
    if (ws->p.prep == NULL && ws->have_last_new_data != 0u) {
        uint8_t *vbh = ws->vbh;
        stfs_status_t vrc;

        stfs_debug_wc_plan = ws->total_clusters;
        stfs_debug_wc_committed = ws->total_clusters;
        stfs_debug_wc_first_missing = (unsigned long long)ws->last_new_data_cluster;
        stfs_debug_k1b_lastb = (unsigned long long)ws->last_new_data_cluster;
#ifdef STFS_META_TRACE_CORRUPT
        (void)fprintf(stderr, "[K1B] plan=%u commit=%u lastb=%u ws->n_new=%u ws->nseg=%u\n",
                      (unsigned)ws->total_clusters, (unsigned)ws->total_clusters,
                      (unsigned)ws->last_new_data_cluster, (unsigned)ws->n_new, (unsigned)ws->nseg);
#endif
        memset(vbh, 0, sizeof(ws->vbh));
        vrc = file_block_io(ctx, ws->last_new_data_cluster, 0u,
                            (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, vbh, NULL, 0u);
        if (vrc == STFS_OK) {
            vrc = file_blockhead_get(vbh, FILE_BH_V2, NULL, NULL, NULL);
        }
        if (vrc != STFS_OK) {
            stfs_debug_site = "write-count-mismatch";
            rc = STFS_ERR_CORRUPT;
            goto append_abort;
        }
        stfs_debug_wc_first_missing = 0u;
    }

    /* 从这里起新块/新映射块已在盘上 ⇒ 任何失败都必须自己回收（append_abort）。 */
    *ws->p.out_applied = 1u;
    stfs_debug_append_applied = 1u;

    /* ---- ③④ 旧末块：填入新字节（非洞末块就地改 used；洞末块实体化时新簇整块写）--- */
    if (ws->p.prep == NULL && ws->last_partial != 0u) {
        if (ws->tail_hole != 0u) {
            if (ws->tail_mat != 0u) {
                uint32_t zmark = stfs_meta_ctx_i(ctx)->work_used;
                uint8_t *zbuf = (uint8_t *)stfs_meta_work_acquire(
                    ctx, (uint32_t)(STFS_META_FILE_BLOCKHEAD_BYTES + cap));

                if (zbuf == NULL) {
                    rc = STFS_ERR_BUFFER_TOO_SMALL;
                    goto append_abort;
                }
                memset(zbuf, 0, (size_t)STFS_META_FILE_BLOCKHEAD_BYTES + (size_t)ws->lused);
                memcpy(zbuf + STFS_META_FILE_BLOCKHEAD_BYTES + ws->lused, ws->p.write_base, (size_t)ws->fill);
                file_blockhead_put(zbuf, FILE_BH_V2, 0u, ws->lused + ws->fill,
                                   (ws->n_new == 0u)
                                       ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                rc = stfs_st_cluster_write_headed(
                    ctx->storage_handle, ws->tail_new_cluster,
                    zbuf, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                    zbuf + STFS_META_FILE_BLOCKHEAD_BYTES, ws->lused + ws->fill,
                    (uint32_t)STFS_ST_PURPOSE_NORMAL, &ws->res);
                stfs_meta_ctx_i(ctx)->work_used = zmark;
                if (rc != STFS_OK) { goto append_abort; }
            }
        } else {
            file_blockhead_put(ws->bhdr, FILE_BH_V2, 0u, ws->lused + ws->fill,
                               (ws->n_new > 0u) ? 0u
                                            : (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST);
            if (g_stfs_append_tail_merge != 0 && ctx->io_scratch != NULL &&
                ctx->io_scratch_bytes >= ctx->payload_bytes) {
                uint8_t *tb = ctx->io_scratch;

                rc = file_block_io(ctx, ws->last_cluster, 0u, ctx->payload_bytes, tb, NULL,
                                   (uint32_t)STFS_VERIFY_CRC32C);
                if (rc != STFS_OK) { goto append_abort; }
                memcpy(tb, ws->bhdr, (size_t)STFS_META_FILE_BLOCKHEAD_BYTES);
                if (ws->fill > 0u) {
                    memcpy(tb + STFS_META_FILE_BLOCKHEAD_BYTES + ws->lused, ws->p.write_base, (size_t)ws->fill);
                }
                ws->tail_hdr_touched = 1u;
                rc = file_block_io(ctx, ws->last_cluster, 0u, ctx->payload_bytes, NULL, tb, 0u);
                g_stfs_dbg_tail_merge_ops++;
                if (rc != STFS_OK) { goto append_abort; }
            } else {
                if (ws->fill > 0u) {
                    rc = file_block_io(ctx, ws->last_cluster,
                                       (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES + ws->lused, ws->fill,
                                       NULL, ws->p.write_base, 0u);
                    if (rc != STFS_OK) { goto append_abort; }
                }
                ws->tail_hdr_touched = 1u;
                rc = file_block_io(ctx, ws->last_cluster, 0u,
                                   (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, NULL, ws->bhdr, 0u);
                if (rc != STFS_OK) { goto append_abort; }
            }
        }
    }

    /* ---- ⑤ 属性记录 + 文件对象新头，**同一事务**提交（可见性在此翻转）---------- */
    ws->p.at->size_bytes = ws->p.new_size;
    if (ws->p.prep != NULL && ws->prep_tail_replace != 0u) {
        ws->p.at->alloc_bytes += (uint64_t)ws->n_new * (uint64_t)ctx->ledger.cluster_size;
    } else {
        ws->p.at->alloc_bytes += (uint64_t)ws->total_clusters * (uint64_t)ctx->ledger.cluster_size;
    }
    ws->p.at->reserved_bytes = 0u;
    ws->p.at->modified_ns = stfs_meta_now_ns(ctx);
    rc = stfs_meta_attrs_area_put_v1_any(ws->p.pbuf + ws->p.dh->attrs_off, ws->p.dh->attrs_cap,
                                         stfs_meta_attr_stride_for_version(ws->p.dh->version),
                                         ws->p.slot->attrs_slot, ws->p.at);
    if (rc != STFS_OK) { goto append_abort; }
    if (ws->map_changed != 0u) {
        uint32_t flags2 = (uint32_t)STFS_META_FILE_FLAG_LARGE |
                          ((ws->em.has_hole != 0u) ? (uint32_t)STFS_META_FILE_FLAG_SPARSE : 0u);

        if (stfs_meta_filehead_init(ws->fhbuf, (uint32_t)sizeof(ws->fhbuf)) == 0u) {
            rc = STFS_ERR_NO_SPACE;
            goto append_abort;
        }
        /* ★H-279：新头 first_blk 必须取**新映射首段**（发射器已按最后推入的映射算出
         *   em.first_first；洞居首时仍是 STFS_CLUSTER_NONE）。旧代码固定抄 old_head->first_blk：
         *   文件首块原本是洞（truncate 0→2048 整洞，first_blk=NONE）后再 EOF 追加时，
         *   tail_mat 把首块洞实体化成新数据簇、新映射首段已是实体簇，而新头仍写 NONE
         *   ⇒ 读校验 file_map_validate_stream_impl「首段 == 头 first_blk」判 CORRUPT。
         *   与 overwrite_fast 同口径（它用 ws->em.first_first），不改映射生成/洞哨兵约定。 */
        filehead_put_fields(ws->fhbuf, flags2, 1u, ws->em.first_first, ws->old_blocks + ws->n_new);
        file_wr_u64(ws->fhbuf + STFS_META_FILE_OFF_MAP_BLK, ws->new_map);
        file_wr_u32(ws->fhbuf + STFS_META_FILE_OFF_MAP_VERSION,
                    (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK);
        new_payload = ws->fhbuf;
        new_payload_len = STFS_META_FILEHEAD_BYTES;
    }
    rc = file_cg_precommit(ctx, ws->ext.total + 2u + ((ws->p.prep != NULL && ws->prep_tail_replace != 0u) ? 1u : 0u), &cg_saved, &cg_forced);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_begin(ws->p.volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(ws->p.volume, ws->p.chunk_subj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)ws->p.chunk_subj->a, 0u, 0u, ws->p.pbuf, ws->p.plen);
    }
    if (rc == STFS_OK && new_payload != NULL) {
        rc = stfs_meta_txn_stage_write(ws->p.volume, &ws->p.slot->subject, (uint32_t)STFS_META_OBJ_FILE,
                                       (uint64_t)ws->p.slot->subject.a, 0u, 0u, new_payload,
                                       new_payload_len);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(ws->p.volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    file_cg_precommit_end(ctx, cg_saved, cg_forced);
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(ws->p.volume, txn);
        goto append_abort;
    }
    /* H-27：pending 组内登记新数据段 + 新映射链供回滚撤销。 */
    if (stfs_meta_cg_pending(ctx) != 0u) {
        file_cg_undo_extents(ctx, &ws->ext);
        if (ws->map_changed != 0u) {
            (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_MAP,
                                        (uint64_t)ws->new_map, (uint64_t)ws->old_blocks + (uint64_t)ws->n_new, 0u, 0u);
        }
    }
    if (ws->p.prep != NULL && ws->prep_tail_replace != 0u) {
        stfs_cluster_t old_tail = (stfs_cluster_t)ws->p.prep->tok->old_tail_cluster;
        if (file_cg_defer(ctx, STFS_META_CG_REL_EXTENT_OLD, (uint64_t)old_tail, 1u, 0u, 0u) == 0) {
            file_free_old_extent(ctx, old_tail, 1u);
        }
    }
    /* 提交成功 ⇒ 旧映射链（新头已不再引用）才释放；映射未变（ws->n_new==0 且末块就地在位）时
     *   **不释放**旧映射链（旧头仍指向它 —— 旧实现此处无条件释放会留下悬空 map_blk）。 */
    if (ws->map_changed != 0u && ws->p.old_head->map_blk != 0u) {
        /* 旧映射链是**已提交旧版本**：数据段仍被新映射复用，只按旧版本语义归还映射块
         * 本身（快照/引用计数仍需它时只减边不还簇），不得走"新链"直还。 */
        file_map_release_map_only(ctx, ws->p.old_head->map_blk, (uint64_t)ws->old_blocks);
    }
    return STFS_OK;

append_abort:
    if (ws->tail_hdr_touched != 0u) {
        file_blockhead_put(ws->bhdr, FILE_BH_V2, 0u, ws->lused,
                           (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST);
        (void)file_block_io(ctx, ws->last_cluster, 0u,
                            (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, NULL, ws->bhdr, 0u);
    }
    file_map_emit_abort(&ws->em, 0u);
    if (ws->p.prep != NULL) { prep_mark_release(ws->p.prep); }
    file_extent_log_release_all(&ws->ext);
    /* 统一出口：任何非良性/非资源错误（含 file_extent_cursor_take CORRUPT、数据/映射
     * 写失败等）都必须置 applied=1；OK/NO_SPACE/BUFFER_TOO_SMALL 保持 0 供回退。 */
    if (rc != STFS_OK && rc != STFS_ERR_NO_SPACE && rc != STFS_ERR_BUFFER_TOO_SMALL) {
        *ws->p.out_applied = 1u;
    }
    return rc;
}

/* ★ task-203（PROPOSAL-提交粒度与映射更新-2026-12-03 更正 §修法1）：覆盖写快路。
 *   旧路（file_data_relayout_impl 的整链重排）把**每次覆盖写**读全长、整链重写一遍（O(N²)）；
 *   本快路只重写被写区间涉及的块（[b0,b1]），其余旧簇/旧段原样复用，只把被替换块的新簇
 *   按块序混进段表、重新发射一份新映射块 —— 写/读放大 ∝ max(受影响块, 1)，与文件全长无关。
 *   触发判据（任一不满足 ⇒ *out_applied=0，调用方原路回退整链重排）：
 *     · 同尺寸、写区间在旧尺寸内（纯覆盖，不改大小/不扩容/不截断）；
 *     · 旧头是独立簇块链 + v2 + BLOCK 映射 + 映射无洞（稀疏走整链重排）；
 *     · 映射装载/自洽校验通过（mfirst[0]==first_blk，Σ段长==block_count）。
 *   CoW/提交顺序（与 cow.c 的提交点一致）：
 *     ① 新数据块写进**新分配**的簇（提交前无人引用）；
 *     ② 新映射块用 file_map_chain_emit 发射（同样无人引用；旧映射块一个字节不碰）；
 *     ③ 同一事务提交"父目录属性记录 + 新文件头（first_blk 可随块 0 重写而变化 / map_blk 指新映射）"；
 *     ④ **提交成功之后**才释放旧映射链与被替换掉的旧数据块。
 *   提交前任何失败：新簇/新映射块全部归还，旧头/旧映射/旧块完整如初（旧视图始终自洽）。
 *   编译开关 STFS_META_OW_FAST=0 可整段关掉（逐字回到旧行为，用于 A/B 与变异自证）。 */
#ifndef STFS_META_OW_FAST
#define STFS_META_OW_FAST 1
#endif

typedef struct file_overwrite_fast_params_t {
    stfs_handle_t volume;
    stfs_meta_handle_slot_t *slot;
    uint64_t new_size;
    uint64_t old_size;
    uint64_t write_off;
    const uint8_t *write_base;
    uint64_t write_len;
    const uint8_t *old_payload;
    uint32_t old_payload_len;
    const stfs_meta_file_head_t *old_head;
    uint8_t *pbuf;
    uint32_t plen;
    const stfs_meta_dir_head_t *dh;
    const stfs_subject_t *chunk_subj;
    stfs_file_attrs_t *at;
    uint32_t hole_mode;
    uint32_t *out_applied;
    stfs_meta_file_prep_t *prep;
} file_overwrite_fast_params_t;

typedef struct file_overwrite_fast_state {
    stfs_cluster_t rf;
    stfs_meta_context_t *ctx;
    uint32_t i;
    stfs_status_t rc;
    uint32_t cap;
    uint32_t old_blocks;
    uint32_t old_runs;
    uint32_t old_has_hole;
    uint32_t old_data_aff;
    uint64_t b0_64;
    uint64_t b1_64;
    uint64_t wend;
    uint32_t b0;
    uint32_t b1;
    uint32_t n_aff;
    uint32_t ndata;
    uint32_t nseg;
    uint32_t got;
    uint32_t tail_split;
    uint32_t tail_is_data;
    stfs_cluster_t new_map;
    stfs_cluster_t new_first;
    uint32_t sporadic_create;
    /* task-17①c：受影响区间的旧数据段在 emit 扫描时一次收齐，提交成功后直接归还；
     * 超上限才回退旧的全链 release 扫描（避免每笔 4K 覆写多扫一遍旧映射链）。 */
    stfs_cluster_t rel_first[16];
    uint32_t rel_cnt[16];
    uint32_t rel_n;
    uint32_t rel_overflow;
    stfs_txn_id_t txn;
    uint32_t ac;
    stfs_seq_t seq;
} file_overwrite_fast_state_t;

typedef struct file_overwrite_fast_work {
    file_reader_t rd;
    uint8_t ow_heads[FILE_IO_BATCH_MAX * STFS_META_FILE_BLOCKHEAD_BYTES];
    /* 2026-12-21（GUI4 SO 定因 / 拆 256 段内存墙）：大块全在工作区；旧 256 段数组整体删除。 */
    stfs_subject_t subjects[8];
    stfs_st_io_result_t iores;
    uint8_t fhbuf[STFS_META_FILEHEAD_BYTES];
    uint8_t bhdr[STFS_META_FILE_BLOCKHEAD_BYTES];
    file_extent_log_t ext;
    file_extent_cursor_t ec;
    file_map_emit_t em;
    file_map_stream_t st;
    file_overwrite_fast_params_t p;
    file_overwrite_fast_state_t s;
} file_overwrite_fast_work_t;

static stfs_status_t file_overwrite_fast_impl(file_overwrite_fast_work_t *ws);

static stfs_status_t file_overwrite_fast(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                       uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                       const uint8_t *write_base, uint64_t write_len,
                                       const uint8_t *old_payload, uint32_t old_payload_len,
                                       const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                       uint32_t plen, const stfs_meta_dir_head_t *dh,
                                       const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at,
                                       uint32_t hole_mode, uint32_t *out_applied,
                                       stfs_meta_file_prep_t *prep)
{
    stfs_meta_context_t *work_ctx;
    file_overwrite_fast_work_t *ws;
    uint32_t mark;
    stfs_status_t result;

    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    /* 2026-12-30（复审 P1#2）：refcount 开启时旧数据边是整段 (c,3)，覆盖只影响块0
     * 会按子切片 (c,1) release ⇒ 与 refcount 的整段匹配冲突（RANGE 只记 orphan 不释放，
     * 旧数据永久泄漏）。整类退回整链重排（CoW + 整段 release_edge）。 */
    if (stfs_meta_refcount_enabled(work_ctx) != 0u) {
        if (out_applied != NULL) { *out_applied = 0u; }
        return STFS_OK;
    }
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (file_overwrite_fast_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    /* bu final hot-stack: params live in work arena (impl takes only ws). */
    ws->p.volume = volume;
    ws->p.slot = slot;
    ws->p.new_size = new_size;
    ws->p.old_size = old_size;
    ws->p.write_off = write_off;
    ws->p.write_base = write_base;
    ws->p.write_len = write_len;
    ws->p.old_payload = old_payload;
    ws->p.old_payload_len = old_payload_len;
    ws->p.old_head = old_head;
    ws->p.pbuf = pbuf;
    ws->p.plen = plen;
    ws->p.dh = dh;
    ws->p.chunk_subj = chunk_subj;
    ws->p.at = at;
    ws->p.hole_mode = hole_mode;
    ws->p.out_applied = out_applied;
    ws->p.prep = prep;
    result = file_overwrite_fast_impl(ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
    return result;
}

/*
 * ★覆盖写快路（★2026-12-21 改流式：段数不再受 256 内存墙；并接管 FILE_HOLE_CREATE）：
 *   · NONE / PRESERVE：写区间涉及的块一律 CoW 新簇（PRESERVE 保留旧洞；写到的块实体化）；
 *   · CREATE          ：写后整块可判为全零的块记成洞（不分配；旧数据块改洞会在提交后释放）；
 *   其余块原样复用旧簇/旧段；新映射由流式发射器按块序重发（O(本次涉及块 + 映射分片数)）。
 *   触发判据：同尺寸、写区间在旧尺寸内、v2 + BLOCK 映射；映射整链流式校验通过。
 *   CoW/提交顺序不变：新数据块（无人引用）→ 新映射链 → 同事务提交属性+新头 → 提交后才释放
 *   旧映射链与被替换/改洞的旧数据块。失败：归还新簇与新映射片块，旧头/旧映射原样。
 *   编译开关 STFS_META_OW_FAST=0 可整段关掉（逐字回到旧行为，用于 A/B 与变异自证）。
 */
#ifndef STFS_META_OW_FAST
#define STFS_META_OW_FAST 1
#endif

static stfs_status_t file_overwrite_fast_impl(file_overwrite_fast_work_t *ws)
{
    uint32_t cg_saved = 0u, cg_forced = 0u;

    memset(&ws->s, 0, sizeof(ws->s));
    ws->s.ctx = stfs_meta_ctx_of(ws->p.volume);
    ws->s.cap = file_block_cap(ws->s.ctx);
    ws->s.ac = 8u;

    *ws->p.out_applied = 0u;
    if (ws->s.cap == 0u || ws->p.write_len == 0u || ws->p.write_len > (UINT64_MAX - ws->p.write_off)) { return STFS_OK; }
    if (ws->p.new_size != ws->p.old_size || ws->p.write_off > ws->p.old_size || ws->p.write_len > (ws->p.old_size - ws->p.write_off)) { return STFS_OK; }
    if (ws->p.old_head->block_kind != 1u || file_head_is_v2(ws->p.old_head) == 0u ||
        ws->p.old_head->map_version != (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK || ws->p.old_head->map_blk == 0u ||
        ws->p.old_head->block_count == 0u) { return STFS_OK; }
    ws->s.old_blocks = ws->p.old_head->block_count;
    ws->s.sporadic_create = (ws->p.hole_mode == (uint32_t)FILE_HOLE_CREATE) ? 1u : 0u;
    ws->s.wend = ws->p.write_off + ws->p.write_len;
    ws->s.b0_64 = ws->p.write_off / (uint64_t)ws->s.cap;
    ws->s.b1_64 = (ws->s.wend - 1u) / (uint64_t)ws->s.cap;
    if (ws->s.b0_64 > 0xFFFFFFFFull || ws->s.b1_64 > 0xFFFFFFFFull) { return STFS_OK; }
    ws->s.b0 = (uint32_t)ws->s.b0_64;
    ws->s.b1 = (uint32_t)ws->s.b1_64;
    if (ws->s.b1 >= ws->s.old_blocks) { return STFS_OK; }
    ws->s.n_aff = ws->s.b1 - ws->s.b0 + 1u;
    file_map_emit_init(&ws->em, ws->s.ctx);
    file_extent_log_init(&ws->ext, ws->s.ctx);

    /* task-17①c-2：旧链校验/旧段收集/受影响旧数据段收集与新映射分片发射**同一遍**（下面
     * emit 循环经 file_map_emit_old_scan_next 逐段补齐全链判据）。此前 `file_map_runs_verify_impl`
     * 整链前置扫描及 reader 自带整链校验都已去掉；旧图损坏在 emit 中途发现 ⇒ 立刻 abort：
     * 已写新分片/未写批归还、新数据段由 ext 日志归还、旧头/旧映射/旧数据一个字节不碰；
     * 且 CORRUPT 原样上浮（不得被当作良性退让）。ndata 预算只依赖受影响块的文件头/洞判定，
     * 不依赖整链扫描 ⇒ 分配量在写新数据前已有。 */
    ws->s.rc = file_reader_init_noverify(ws->s.ctx, ws->p.old_payload, ws->p.old_payload_len,
                                         ws->p.old_head, &ws->rd);
    if (ws->s.rc != STFS_OK) { *ws->p.out_applied = 1u; return ws->s.rc; }
    /* 统计受影响块里需要实体化(非洞)的块数（CREATE 才可能成洞；NONE/PRESERVE 全为数据）。
     *
     * FILE_HOLE_CREATE 行为说明（不改正确性）：`file_block_is_hole` 会读旧映射判"旧字节是否
     * 全零"；若旧图后续片已损坏，`file_reader_range_known_zero` 判不了 ⇒ 保守按"非洞"返回 0，
     * 这一步可能为受影响块**多分配**数据簇（ndata 偏大）。但随后数据填充或 emit 单趟旧链校验
     * 必会命中坏片返回 CORRUPT：`ow_fail_segs/ow_fail_map` 已把 ext 日志里这些多分配的新簇
     * 全部归还，旧图/旧数据一个字节不动，且 applied=1 不进 fallback ⇒ 只是多一次临时分配-归还，
     * 不是泄漏或语义错误。 */
    for (ws->s.i = 0u; ws->s.i < ws->s.n_aff; ws->s.i++) {
        uint32_t k = ws->s.b0 + ws->s.i;
        uint64_t boff = (uint64_t)k * (uint64_t)ws->s.cap;
        uint32_t used = (ws->p.old_size - boff > (uint64_t)ws->s.cap) ? ws->s.cap : (uint32_t)(ws->p.old_size - boff);
        uint32_t hole = 0u;

        if (ws->s.sporadic_create != 0u) {
            hole = file_block_is_hole((uint32_t)FILE_HOLE_CREATE, &ws->rd, boff, used,
                                      ws->p.write_off, ws->p.write_base, ws->p.write_len, ws->p.old_size);
        }
        if (hole == 0u) { ws->s.ndata += 1u; if (ws->s.i + 1u == ws->s.n_aff) { ws->s.tail_is_data = 1u; } }
    }
    /* 分配：主请求（数据块，尾块按段墙纪律单独小请求）。prep 模式直接用 token 预留簇，不分配不写数据。 */
    if (ws->p.prep != NULL) {
        uint32_t have = 0u;
        uint32_t ri;
        ws->s.rc = prep_load_ext(ws->s.ctx, &ws->ext, ws->p.prep);
        if (ws->s.rc != STFS_OK) { goto ow_fail_segs; }
        for (ri = 0u; ri < ws->p.prep->tok->n_runs; ri++) { have += ws->p.prep->tok->runs[ri].count; }
        if (have != ws->s.ndata || (ws->s.ndata > 0u && ws->p.prep->tok->n_runs == 0u)) {
            ws->s.rc = STFS_ERR_CORRUPT;
            goto ow_fail_segs;
        }
        ws->s.nseg = ws->p.prep->tok->n_runs;
        ws->s.got = ws->s.ndata;
    } else if (ws->s.ndata > 0u) {
        uint32_t main_data = ws->s.ndata;

        if (ws->s.n_aff > 1u && (ws->s.wend % (uint64_t)ws->s.cap) != 0u && ws->s.tail_is_data != 0u) {
            ws->s.tail_split = 1u;
            main_data = ws->s.ndata - 1u;
        }
        stfs_debug_site = "ow-alloc-blocks";
        if (main_data > 0u) {
            ws->s.rc = file_alloc_blocks_log(ws->s.ctx, main_data, &ws->ext, &ws->s.nseg, &ws->s.got);
            if (ws->s.rc != STFS_OK) {
                *ws->p.out_applied = 1u;   /* 真失败（多为 NO_SPACE）：整链重排只会申请更多，如实上浮 */
                return ws->s.rc;
            }
            if (ws->s.got != main_data) {
                file_extent_log_release_all(&ws->ext);
                *ws->p.out_applied = 1u;
                return STFS_ERR_NO_SPACE;
            }
        }
        if (ws->s.tail_split != 0u) {
            stfs_cluster_t tc = 0u;

            ws->s.rc = stfs_meta_alloc_clusters(ws->s.ctx, 1u, (uint32_t)STFS_ST_PURPOSE_NORMAL, &tc);
            if (ws->s.rc != STFS_OK) {
                file_extent_log_release_all(&ws->ext);
                *ws->p.out_applied = 1u;
                return ws->s.rc;
            }
            ws->s.rc = file_hold_extent(ws->s.ctx, tc, 1u);
            if (ws->s.rc != STFS_OK) {
                (void)stfs_meta_object_free(ws->s.ctx, tc, 1u);
                file_extent_log_release_all(&ws->ext);
                *ws->p.out_applied = 1u;
                return ws->s.rc;
            }
            if (file_extent_log_add(&ws->ext, tc, 1u) == 0) {
                file_free_new_extent(ws->s.ctx, tc, 1u);
                file_extent_log_release_all(&ws->ext);
                return STFS_OK;   /* 段日志工作区满 ⇒ 良性退让整链重排 */
            }
        }
    }
    file_extent_cursor_init(&ws->ec, &ws->ext);

    /* ① 先写新数据簇（无人引用）：连续满块且新簇物理连续 ⇒ 批量写。 */
    stfs_debug_site = "ow-write-blocks";
    if (ws->p.prep == NULL) {
        uint32_t clu_bytes = ws->s.ctx->payload_bytes + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
        uint32_t nmax = 0u;

        if (ws->s.ctx->io_scratch != NULL && clu_bytes != 0u) {
            nmax = (uint32_t)((uint64_t)ws->s.ctx->io_scratch_bytes / (uint64_t)clu_bytes);
            if (nmax > FILE_IO_BATCH_MAX) { nmax = FILE_IO_BATCH_MAX; }
        }
        ws->s.i = 0u;
        while (ws->s.i < ws->s.n_aff) {
            uint32_t k = ws->s.b0 + ws->s.i;
            uint64_t block_off = (uint64_t)k * (uint64_t)ws->s.cap;
            uint32_t used = (ws->p.old_size - block_off > (uint64_t)ws->s.cap)
                                ? ws->s.cap : (uint32_t)(ws->p.old_size - block_off);
            uint32_t hole = 0u;
            stfs_cluster_t nc = 0u;

            if (ws->s.sporadic_create != 0u) {
                hole = file_block_is_hole((uint32_t)FILE_HOLE_CREATE, &ws->rd, block_off, used,
                                          ws->p.write_off, ws->p.write_base, ws->p.write_len, ws->p.old_size);
            }
            if (hole != 0u) { ws->s.i += 1u; continue; }
            if (file_extent_cursor_take(&ws->ec, &nc) == 0u) {
                ws->s.rc = STFS_ERR_CORRUPT;
                goto ow_fail_segs;
            }
            if (ws->s.sporadic_create == 0u && nmax >= 2u && used == ws->s.cap &&
                block_off >= ws->p.write_off && block_off + (uint64_t)ws->s.cap <= ws->s.wend) {
                uint32_t chunk = 1u;
                uint32_t t;

                while (ws->s.i + chunk < ws->s.n_aff && chunk < nmax &&
                       (uint64_t)ws->ec.rem >= (uint64_t)chunk) {
                    uint32_t kk = ws->s.b0 + ws->s.i + chunk;
                    uint64_t bo = (uint64_t)kk * (uint64_t)ws->s.cap;

                    if (bo < ws->p.write_off || bo + (uint64_t)ws->s.cap > ws->s.wend ||
                        ws->p.old_size - bo < (uint64_t)ws->s.cap) { break; }
                    chunk += 1u;
                }
                if (chunk >= 2u) {
                    for (t = 0u; t < chunk; t++) {
                        uint32_t kt = k + t;

                        file_blockhead_put(ws->ow_heads + (size_t)t * STFS_META_FILE_BLOCKHEAD_BYTES,
                                           FILE_BH_V2, 0u, ws->s.cap,
                                           (kt + 1u == ws->s.old_blocks)
                                               ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                    }
                    memset(&ws->iores, 0, sizeof(ws->iores));
                    ws->iores.struct_size = (uint32_t)sizeof(ws->iores);
                    stfs_st_dbg_op = 1;
                    ws->s.rc = stfs_st_write_clusters_headed(ws->s.ctx->storage_handle, nc, chunk,
                                                       ws->ow_heads,
                                                       (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                       ws->p.write_base + (size_t)(block_off - ws->p.write_off),
                                                       ws->s.cap, ws->s.ctx->io_scratch, ws->s.ctx->io_scratch_bytes,
                                                       (uint32_t)STFS_ST_PURPOSE_NORMAL, &ws->iores);
                    if (ws->s.rc == STFS_OK) {
                        for (t = 1u; t < chunk; t++) {
                            stfs_cluster_t tmpc = 0u;
                            if (file_extent_cursor_take(&ws->ec, &tmpc) == 0u) {
                                ws->s.rc = STFS_ERR_CORRUPT;
                                goto ow_fail_segs;
                            }
                        }
                        ws->s.i += chunk;
                        continue;
                    }
                    ws->s.rc = STFS_OK;   /* 批写失败 ⇒ 本块走单写；底层真错由单写如实报 */
                }
            }
            file_blockhead_put(ws->bhdr, FILE_BH_V2, 0u, used,
                               ((k + 1u) == ws->s.old_blocks)
                                   ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
            if (block_off >= ws->p.write_off && block_off + (uint64_t)used <= ws->s.wend) {
                memset(&ws->iores, 0, sizeof(ws->iores));
                ws->iores.struct_size = (uint32_t)sizeof(ws->iores);
                stfs_st_dbg_op = 1;
                ws->s.rc = stfs_st_cluster_write_headed(ws->s.ctx->storage_handle, nc, ws->bhdr,
                                                  (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                  ws->p.write_base + (size_t)(block_off - ws->p.write_off), used,
                                                  (uint32_t)STFS_ST_PURPOSE_NORMAL, &ws->iores);
            } else {
                ws->s.rc = file_block_fill(ws->s.ctx, nc, block_off, used, ws->p.write_off, ws->p.write_base, ws->p.write_len,
                                     ws->p.old_size, ws->bhdr, &ws->rd);
            }
            if (ws->s.rc != STFS_OK) { goto ow_fail_segs; }
            ws->s.i += 1u;
        }
    }

    /* ② 新映射链（流式发射）：旧段逐段拷贝、受影响块换成新簇/洞（按块序，自动邻接合并）。 */
    stfs_debug_site = "ow-map-emit";
    file_map_emit_init(&ws->em, ws->s.ctx);
    file_extent_cursor_init(&ws->ec, &ws->ext);   /* 写数据已消费一遍 ⇒ 映射按块序重新取簇 */
    {
        ws->s.rf = 0u;
        uint32_t rl = 0u, has = 0u;
        uint64_t base = 0u;

        file_map_emit_old_scan_init(&ws->em, ws->p.old_head, &ws->st);
        for (;;) {
            uint64_t s0, s1;

            ws->s.rc = file_map_emit_old_scan_next(&ws->em, &ws->st, &ws->s.rf, &rl, &has);
            if (ws->s.rc != STFS_OK) { goto ow_fail_map; }
            if (has == 0u) { break; }
            s0 = base;
            s1 = base + (uint64_t)rl;
            if (s1 <= (uint64_t)ws->s.b0 || s0 > (uint64_t)ws->s.b1) {
                ws->s.rc = file_map_emit_push(&ws->em, ws->s.rf, rl);
            } else {
                uint64_t lo = (s0 < (uint64_t)ws->s.b0) ? (uint64_t)ws->s.b0 : s0;
                uint64_t hi = ((s1 - 1u) > (uint64_t)ws->s.b1) ? (uint64_t)ws->s.b1 : (s1 - 1u);
                uint64_t k;

                if (file_run_is_hole(ws->s.rf) == 0u && lo <= hi) {
                    /* 受影响旧数据块数 + 待释放旧数据段（提交成功后归还）。 */
                    ws->s.old_data_aff += (uint32_t)(hi - lo + 1u);
                    if (ws->s.rel_n < 16u) {
                        ws->s.rel_first[ws->s.rel_n] =
                            ws->s.rf + (stfs_cluster_t)(lo - s0);
                        ws->s.rel_cnt[ws->s.rel_n] = (uint32_t)(hi - lo + 1u);
                        ws->s.rel_n += 1u;
                    } else {
                        if (ws->s.rel_overflow == 0u) {
                            ws->s.rel_overflow = 1u;
                            g_stfs_dbg_fast_rel_overflow++;
                        }
                    }
                }
                if (s0 < (uint64_t)ws->s.b0) {
                    uint32_t plen2 = (uint32_t)((uint64_t)ws->s.b0 - s0);

                    ws->s.rc = file_map_emit_push(&ws->em,
                                            file_run_is_hole(ws->s.rf) ? (stfs_cluster_t)STFS_CLUSTER_NONE : ws->s.rf,
                                            plen2);
                    if (ws->s.rc != STFS_OK) { goto ow_fail_map; }
                }
                for (k = lo; k <= hi; k++) {
                    uint32_t kk = (uint32_t)k;
                    uint64_t block_off = (uint64_t)kk * (uint64_t)ws->s.cap;
                    uint32_t used = (ws->p.old_size - block_off > (uint64_t)ws->s.cap)
                                        ? ws->s.cap : (uint32_t)(ws->p.old_size - block_off);
                    uint32_t hole = 0u;

                    if (ws->s.sporadic_create != 0u) {
                        hole = file_block_is_hole((uint32_t)FILE_HOLE_CREATE, &ws->rd, block_off, used,
                                                  ws->p.write_off, ws->p.write_base, ws->p.write_len, ws->p.old_size);
                    }
                    if (hole != 0u) {
                        ws->s.rc = file_map_emit_push(&ws->em, (stfs_cluster_t)STFS_CLUSTER_NONE, 1u);
                    } else {
                        stfs_cluster_t c = 0u;

                        if (file_extent_cursor_take(&ws->ec, &c) == 0u) {
                            ws->s.rc = STFS_ERR_CORRUPT;
                        } else {
                            ws->s.rc = file_map_emit_push(&ws->em, c, 1u);
                        }
                    }
                    if (ws->s.rc != STFS_OK) { goto ow_fail_map; }
                }
                if (hi < s1 - 1u) {
                    uint32_t plen2 = (uint32_t)(s1 - 1u - hi);

                    ws->s.rc = file_map_emit_push(&ws->em,
                                            file_run_is_hole(ws->s.rf)
                                                ? (stfs_cluster_t)STFS_CLUSTER_NONE
                                                : (ws->s.rf + (stfs_cluster_t)((hi + 1u) - s0)),
                                            plen2);
                }
            }
            if (ws->s.rc != STFS_OK) { goto ow_fail_map; }
            base = s1;
        }
    }
    g_stfs_dbg_wb_snap = g_stfs_dbg_wb_of(ws->s.ctx);
    ws->s.rc = file_map_emit_finish(&ws->em, &ws->s.new_map);
    g_stfs_dbg_wb_map += g_stfs_dbg_wb_of(ws->s.ctx) - g_stfs_dbg_wb_snap;
    if (ws->s.rc != STFS_OK) { goto ow_fail_map; }
    ws->s.new_first = ws->em.first_first;

    /* ③ attr 净变化（块计数）：新数据块数 − 受影响旧数据块数；先校验不溢出。 */
    {
        uint64_t cs = (uint64_t)ws->s.ctx->ledger.cluster_size;

        if (ws->s.ndata >= ws->s.old_data_aff) {
            uint64_t add = (uint64_t)(ws->s.ndata - ws->s.old_data_aff) * cs;

            if (add > UINT64_MAX - ws->p.at->alloc_bytes) { ws->s.rc = STFS_ERR_CORRUPT; goto ow_fail_map; }
        } else {
            uint64_t sub = (uint64_t)(ws->s.old_data_aff - ws->s.ndata) * cs;

            if (sub > ws->p.at->alloc_bytes) { ws->s.rc = STFS_ERR_CORRUPT; goto ow_fail_map; }
        }
    }
    if (stfs_meta_filehead_init(ws->fhbuf, (uint32_t)sizeof(ws->fhbuf)) == 0u) {
        ws->s.rc = STFS_ERR_NO_SPACE;
        goto ow_fail_map;
    }
    {
        uint32_t flags2 = (uint32_t)STFS_META_FILE_FLAG_LARGE |
                          ((ws->em.has_hole != 0u) ? (uint32_t)STFS_META_FILE_FLAG_SPARSE : 0u);

        filehead_put_fields(ws->fhbuf, flags2, 1u, ws->s.new_first, ws->s.old_blocks);
    }
    file_wr_u64(ws->fhbuf + STFS_META_FILE_OFF_MAP_BLK, ws->s.new_map);
    file_wr_u32(ws->fhbuf + STFS_META_FILE_OFF_MAP_VERSION,
                (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK);
    {
        uint64_t cs = (uint64_t)ws->s.ctx->ledger.cluster_size;

        if (ws->s.ndata >= ws->s.old_data_aff) {
            ws->p.at->alloc_bytes += (uint64_t)(ws->s.ndata - ws->s.old_data_aff) * cs;
        } else {
            ws->p.at->alloc_bytes -= (uint64_t)(ws->s.old_data_aff - ws->s.ndata) * cs;
        }
    }
    ws->p.at->modified_ns = stfs_meta_now_ns(ws->s.ctx);
    ws->s.rc = stfs_meta_attrs_area_put_v1_any(ws->p.pbuf + ws->p.dh->attrs_off, ws->p.dh->attrs_cap,
                                      stfs_meta_attr_stride_for_version(ws->p.dh->version),
                                      ws->p.slot->attrs_slot, ws->p.at);
    if (ws->s.rc != STFS_OK) { goto ow_fail_map; }
    ws->s.rc = file_cg_precommit(ws->s.ctx, ws->ext.total + 2u, &cg_saved, &cg_forced);
    if (ws->s.rc == STFS_OK) {
        ws->s.rc = stfs_meta_txn_begin(ws->p.volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &ws->s.txn, NULL);
    }
    if (ws->s.rc == STFS_OK) {
        ws->s.rc = stfs_meta_txn_stage_write(ws->p.volume, ws->p.chunk_subj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)ws->p.chunk_subj->a, 0u, 0u, ws->p.pbuf, ws->p.plen);
    }
    if (ws->s.rc == STFS_OK) {
        ws->s.rc = stfs_meta_txn_stage_write(ws->p.volume, &ws->p.slot->subject, (uint32_t)STFS_META_OBJ_FILE,
                                       (uint64_t)ws->p.slot->subject.a, 0u, 0u, ws->fhbuf,
                                       STFS_META_FILEHEAD_BYTES);
    }
    if (ws->s.rc == STFS_OK) {
        ws->s.rc = stfs_meta_txn_commit(ws->p.volume, ws->s.txn, 0u, &ws->s.seq, ws->subjects, &ws->s.ac, NULL);
    }
    file_cg_precommit_end(ws->s.ctx, cg_saved, cg_forced);
    if (ws->s.rc != STFS_OK) {
        (void)stfs_meta_txn_abort(ws->p.volume, ws->s.txn);
        goto ow_fail_map;
    }

    /* H-27：pending 组内提交仍是 defer ⇒ 先登记本次新分配的数据段 + 新映射链供回滚撤销
     * （成功关闭丢弃、组回滚归还；否则回滚后这些新簇会泄漏并让 LRU 残留）。 */
    if (stfs_meta_cg_pending(ws->s.ctx) != 0u) {
        file_cg_undo_extents(ws->s.ctx, &ws->ext);
        (void)stfs_meta_cg_rel_push(ws->s.ctx, STFS_META_CG_REL_UNDO_NEW_MAP,
                                    (uint64_t)ws->s.new_map, (uint64_t)ws->s.old_blocks, 0u, 0u);
    }
    /* ④ 提交成功后释放旧版本：**先**沿仍存活的旧映射枚举并归还被替换/改洞的旧数据块，
     *   **最后**才归还旧映射链自身的片块（若先放映射再读旧映射，分配器可能复用该簇 ⇒ 读脏）。
     *   旧数据/旧映射都走旧版本释放入口（快照/引用计数仍持有边时只减边不还簇）。
     * H-27：pending 组内提交仍是 defer（D/E 未落盘）⇒ 必须把这次范围退休延到组关闭之后：
     *   入队一个 BLOCK_RANGE 描述符（组关闭时按仍未释放的旧映射遍历，先数据后映射）。 */
    if (file_cg_defer(ws->s.ctx, STFS_META_CG_REL_BLOCK_RANGE, (uint64_t)ws->p.old_head->map_blk,
                      (uint64_t)ws->s.old_blocks, (uint64_t)ws->s.b0, (uint64_t)ws->s.b1) == 0) {
        if (ws->s.rel_overflow == 0u) {
            /* task-17①c 快路：旧数据段已在 emit 扫描时收齐，不再重走整条旧映射链。 */
            uint32_t q;

            for (q = 0u; q < ws->s.rel_n; q++) {
                if (file_cluster_ok(ws->s.ctx, ws->s.rel_first[q]) != 0u) {
                    file_free_old_extent(ws->s.ctx, ws->s.rel_first[q], ws->s.rel_cnt[q]);
                }
            }
        } else {
            ws->s.rf = 0u;
            uint32_t rl = 0u, has = 0u;
            uint64_t base = 0u;

            file_map_stream_init(&ws->st, ws->s.ctx, ws->p.old_head->map_blk, (uint64_t)ws->s.old_blocks);
            for (;;) {
                ws->s.rc = file_map_stream_next(&ws->st, &ws->s.rf, &rl, &has);
                if (ws->s.rc != STFS_OK || has == 0u) { break; }
                if (file_run_is_hole(ws->s.rf) == 0u) {
                    uint64_t s0 = base;
                    uint64_t s1 = base + (uint64_t)rl;

                    if (s1 > (uint64_t)ws->s.b0 && s0 <= (uint64_t)ws->s.b1) {
                        uint64_t lo = (s0 < (uint64_t)ws->s.b0) ? (uint64_t)ws->s.b0 : s0;
                        uint64_t hi = ((s1 - 1u) > (uint64_t)ws->s.b1) ? (uint64_t)ws->s.b1 : (s1 - 1u);

                        if (lo <= hi) {
                            stfs_cluster_t first2 = ws->s.rf + (stfs_cluster_t)(lo - s0);
                            uint32_t cnt = (uint32_t)(hi - lo + 1u);

                            if (file_cluster_ok(ws->s.ctx, first2) != 0u) {
                                file_free_old_extent(ws->s.ctx, first2, cnt);
                            }
                        }
                    }
                }
                base += (uint64_t)rl;
            }
        }
        file_map_release_map_only(ws->s.ctx, ws->p.old_head->map_blk, (uint64_t)ws->s.old_blocks);
    }
    *ws->p.out_applied = 1u;
    return STFS_OK;

ow_fail_map:
    file_map_emit_abort(&ws->em, 0u);
ow_fail_segs:
    if (ws->p.prep != NULL) { prep_mark_release(ws->p.prep); }
    file_extent_log_release_all(&ws->ext);
    if (ws->s.rc == STFS_OK) { return STFS_OK; }
    if (ws->s.rc == STFS_ERR_NO_SPACE || ws->s.rc == STFS_ERR_BUFFER_TOO_SMALL) { return STFS_OK; }
    /* 旧图损坏/真失败：无论从 map 发射失败还是数据填充/读写失败到达这里，都已由快路
     * 承担并回收（旧图/旧数据未动、新簇已归还）⇒ applied=1，禁止调用方当良性退让重试。 */
    *ws->p.out_applied = 1u;
    return ws->s.rc;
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
/* ★2026-12-03 只读取证：追加快路的命中/退化计数（定义见文件上部；仅诊断用途）。 */
unsigned long long g_stfs_dbg_fast_applied = 0ull;
unsigned long long g_stfs_dbg_fast_fallback = 0ull;

typedef struct file_data_relayout_work {
    file_reader_t rd;
    uint8_t dbuf[STFS_META_DIR_CAP_BYTES];
    /* 2026-12-21（GUI4 SO 定因）：relayout_impl 同在写事务调用栈上；acc/fhbuf 移出内核栈（省 ~360 B）。 */
    stfs_subject_t subjects[8];
    uint8_t fhbuf[STFS_META_FILEHEAD_BYTES];
    uint8_t chunk[512];   /* b251：原 512 B 栈局部挪入工作区（hot-stack frame 1336→≤1100） */
    /* ★2026-12-21（拆 256 段内存墙）：段表不再进 [256] 定长数组 —— 重排写块时把位置记进
     *   块序段日志（工作区按需分块），随后直接流式喂给映射发射器。 */
    file_chain_write_work_t cw;
    file_chain_seg_log_t map_log;
    file_map_emit_t em;
    file_map_stream_t map_st;
} file_data_relayout_work_t;

static stfs_status_t file_data_relayout_impl(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                       uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                       const uint8_t *write_base, uint64_t write_len,
                                       uint32_t sparse,
                                       uint8_t *old_payload, uint32_t old_payload_len,
                                       const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                       uint32_t plen, const stfs_meta_dir_head_t *dh,
                                       const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at, file_data_relayout_work_t *ws);

static stfs_status_t file_data_relayout(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                       uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                       const uint8_t *write_base, uint64_t write_len,
                                       uint32_t sparse,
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
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (file_data_relayout_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_data_relayout_impl(volume, slot, new_size, old_size, write_off, write_base, write_len,
                                     sparse, old_payload, old_payload_len, old_head, pbuf, plen, dh,
                                     chunk_subj, at, ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
    return result;
}

static stfs_status_t file_data_relayout_impl(stfs_handle_t volume, stfs_meta_handle_slot_t *slot,
                                       uint64_t new_size, uint64_t old_size, uint64_t write_off,
                                       const uint8_t *write_base, uint64_t write_len,
                                       uint32_t sparse,
                                       uint8_t *old_payload, uint32_t old_payload_len,
                                       const stfs_meta_file_head_t *old_head, uint8_t *pbuf,
                                       uint32_t plen, const stfs_meta_dir_head_t *dh,
                                       const stfs_subject_t *chunk_subj, stfs_file_attrs_t *at, file_data_relayout_work_t *ws)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_txn_id_t txn = 0u;
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    const uint8_t *new_payload = old_payload;
    uint32_t new_payload_len = STFS_META_FILE_PAYLOAD_BYTES;
    uint64_t new_alloc = 0u;
    uint64_t new_reserved = 0u;
    stfs_cluster_t new_first = 0u;
    uint32_t new_count = 0u;
    uint32_t new_chain_blocks = 0u;      /* > 0 ⇒ 需要失败时回收新链 */
    uint32_t cg_saved = 0u, cg_forced = 0u;
    /* H-40：布局 A（new_size <= 载荷数据字节，含 truncate 到 0）不会经过 file_chain_write，
     * 但公共尾部在组 pending 时仍会对 ws->cw.alloc 调 undo/估算任务数 ⇒ 必须先把段日志
     * 初始化为空。否则读到的是工作区旧残留（曾含 ctx-first 结构，head/next=ctx → 0x50）。 */
    file_extent_log_init(&ws->cw.alloc, ctx);
    if (old_head->map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
        /* ★task-236a：map3 的改写/截断闸门已撤 —— 旧内容读取走 file_reader_init_any() 的 mode 4
         *   （整表校验 + 逐页解码的连续字节流）；新布局照旧走上面的布局 A/B。 */
    }
    /*
     * ★ I4（稀疏）：本次重排的判零档位（写路径唯一的洞策略输入，见 `file_chain_write()`）。
     *   · `sparse != 0` ⇒ 允许**造新洞**（全零块不占簇）；
     *   · 旧头置了 `STFS_META_FILE_FLAG_SPARSE` ⇒ **保留旧洞**（截断 / 非稀疏覆盖一个本就有洞的
     *     文件：不能一次覆盖就把整个文件实体化）；
     *   · 两者都不是 ⇒ `FILE_HOLE_NONE`（逐字旧行为 —— 这是"非稀疏回归"的锚点）。
     */
    uint32_t hole_mode = FILE_HOLE_NONE;
    if (sparse != 0u) {
        hole_mode = FILE_HOLE_CREATE;
    } else if ((old_head->flags & (uint32_t)STFS_META_FILE_FLAG_SPARSE) != 0u) {
        hole_mode = FILE_HOLE_PRESERVE;
    } else if (write_len == 0u && new_size > old_size) {
        /* 2026-12-21（BIGFILE A 修 · NTFS VDL 语义）：EOF 纯扩**不零写整份** ——
         *   新增尾部块按洞记账（不占簇、不落零盘；读未写区由 reader 的洞分支补 0）。
         *   写侧以后写入这些块时按洞实体化（overwrite fast 支持洞段）。 */
        hole_mode = FILE_HOLE_PRESERVE;
    }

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
    /* R1 v2：位置映射（独立映射块 ✓）；块序段表流式进发射器（不驻留定长数组）。 */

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
    applied = 0u;
    rc = STFS_OK;
    /* ★D-root（2026-12-22）：SetLength 的纯扩/纯缩（write_len==0）走元数据重映射：
     *   旧数据簇原地保留，只改映射段（扩 = 追加洞段；缩 = 映射截断 + 提交后按段释放尾部旧簇）。
     *   条件放宽到：缩任意尺寸；扩只要求**旧尺寸块对齐**（旧末块已满，才能成为新非末块）——
     *   新尺寸可不对齐（末块是洞，读补 0）。旧尺寸非对齐且扩（末块 used<cap 变非末块）仍回退整链。
     *   映射语义只有 file_map_stream + file_map_emit 这一套。 */
    if (write_len == 0u && old_head->map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK &&
        old_head->block_kind == 1u && old_head->first_blk != 0u &&
        old_head->block_count != 0u && old_head->map_blk != 0u &&
        file_head_is_v2(old_head) != 0u && old_size > 0u && new_size > 0u &&
        /* 2026-12-30（复审 P0#1）：有快照或 COW 克隆（refcount 开）时旧末块被冻结版本共享，
         * D-root 原地改 used/清零会改坏旧版本 ⇒ 整类回退整链重排（CoW + 整段释放）。 */
        stfs_meta_has_snapshots(ctx) == 0u && stfs_meta_refcount_enabled(ctx) == 0u) {
        uint32_t rcap = file_block_cap(ctx);
        stfs_meta_dbg_rs_try += 1ull;
        stfs_meta_dbg_rs_old_mod = (rcap != 0u) ? (old_size % (uint64_t)rcap) : 0xFFFFFFFFull;
        if (rcap != 0u) {
            uint64_t nb64 = (new_size + (uint64_t)rcap - 1u) / (uint64_t)rcap;
            uint64_t ob = (uint64_t)old_head->block_count;
            uint32_t nb = (uint32_t)nb64;
            uint64_t old_total = 0u;
            uint32_t base = 0u, kept_data = 0u, has_hole = 0u;
            uint32_t new_rem = (uint32_t)(new_size % (uint64_t)rcap);
            stfs_cluster_t map2 = 0u;
            uint32_t map_done = 0u;
            int pe_ok = 1;
            /* H-27 复审 P0：需要改末块（used/LAST/清零尾部）时不再原地改写旧簇 ——
             * 基线上旧文件头/旧映射仍指同一簇（组回滚、组落盘前崩机、或同步提交 D 失败
             * 都会回到 base 版本），原地改 used/清零会改坏旧版本。改为 CoW：分配新簇写新末块，
             * 新映射指向新簇；旧末块在提交成功后才释放（组内则延到组关闭 E）。
             * 取舍（H-33⑧）：极满卷拿不到那 1 个新簇时本支失败并回退整链重排（同样可能
             * 如实 NO_SPACE）——正确性优先于旧的原地改写（后者在失败/回滚时损坏 base 版本）。 */
            stfs_cluster_t cow_new = 0u;    /* CoW 新末块簇（0=本次无需改末块） */
            stfs_cluster_t cow_old = 0u;    /* 被替换的旧末块簇（提交成功后才释放/退休） */
            uint32_t cow_blkidx = 0u;
            uint32_t cow_used = 0u;
            uint32_t cow_last = 0u;
            uint32_t cow_zero_from = 0u;
            uint32_t cow_need = 0u;

            do {
                if (nb64 == 0u || nb64 > (uint64_t)UINT32_MAX) { break; }
                /* ① 判定是否需要改末块（缩且 new_rem!=0 改新末块；扩且旧末块非对齐改旧末块） */
                if (new_size < old_size && new_rem != 0u) {
                    cow_need = 1u;
                    cow_blkidx = nb - 1u;
                    cow_used = new_rem;
                    cow_last = 1u;
                    cow_zero_from = new_rem;
                } else if (new_size > old_size && (old_size % (uint64_t)rcap) != 0u) {
                    uint32_t target_used = (nb > (uint32_t)ob) ? rcap : new_rem;
                    if (target_used == 0u || target_used > rcap) { break; }   /* 旧行为：回退整链重排 */
                    cow_need = 1u;
                    cow_blkidx = (uint32_t)ob - 1u;
                    cow_used = target_used;
                    cow_last = (nb == (uint32_t)ob) ? 1u : 0u;
                    cow_zero_from = (uint32_t)(old_size % (uint64_t)rcap);
                }
                if (cow_need != 0u) {
                    stfs_cluster_t rf0 = 0u;
                    uint32_t rl0 = 0u, has0 = 0u;
                    uint64_t bp0 = 0u;
                    file_map_stream_init(&ws->map_st, ctx, old_head->map_blk, ob);
                    for (;;) {
                        rc = file_map_stream_next(&ws->map_st, &rf0, &rl0, &has0);
                        if (rc != STFS_OK || has0 == 0u || rl0 == 0u) { break; }
                        if ((uint64_t)cow_blkidx >= bp0 &&
                            (uint64_t)cow_blkidx < bp0 + (uint64_t)rl0) {
                            if (file_run_is_hole(rf0) == 0u) {
                                cow_old = rf0 + (stfs_cluster_t)((uint64_t)cow_blkidx - bp0);
                            }
                            break;
                        }
                        bp0 += (uint64_t)rl0;
                    }
                    if (cow_old == 0u) {
                        cow_need = 0u;
                        /* 缩且新末块找不到数据簇（旧实现回退整链）；扩且旧末块是洞：无需改块。 */
                        if (new_size < old_size) { break; }
                    }
                }
                if (cow_need != 0u && cow_old != 0u) {
                    uint8_t *pl = NULL;
                    uint32_t hused = 0u;
                    uint32_t plmark = stfs_meta_ctx_i(ctx)->work_used;
                    stfs_status_t prc;

                    prc = stfs_meta_alloc_clusters(ctx, 1u, (uint32_t)STFS_ST_PURPOSE_NORMAL, &cow_new);
                    if (prc != STFS_OK) { cow_new = 0u; break; }   /* 回退整链重排（如实 NO_SPACE 或成功） */
                    prc = file_hold_extent(ctx, cow_new, 1u);
                    if (prc != STFS_OK) {
                        (void)stfs_meta_object_free(ctx, cow_new, 1u);
                        cow_new = 0u;
                        break;
                    }
                    pl = (uint8_t *)stfs_meta_work_acquire(ctx, ctx->payload_bytes);
                    if (pl == NULL) {
                        file_free_new_extent(ctx, cow_new, 1u);
                        cow_new = 0u;
                        break;
                    }
                    prc = file_block_io(ctx, cow_old, 0u, ctx->payload_bytes, pl, NULL,
                                        (uint32_t)STFS_VERIFY_NONE);
                    if (prc == STFS_OK) {
                        prc = file_blockhead_get(pl, FILE_BH_V2, NULL, &hused, NULL);
                        if (prc == STFS_OK && hused < cow_zero_from) { prc = STFS_CORRUPT_CODE(); }
                    }
                    if (prc == STFS_OK) {
                        stfs_st_io_result_t wr;
                        file_blockhead_put(pl, FILE_BH_V2, 0u, cow_used,
                                           (cow_last != 0u)
                                               ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                        memset(pl + STFS_META_FILE_BLOCKHEAD_BYTES + cow_zero_from, 0,
                               (size_t)(rcap - cow_zero_from));
                        memset(&wr, 0, sizeof(wr));
                        wr.struct_size = (uint32_t)sizeof(wr);
                        prc = stfs_st_cluster_write_headed(ctx->storage_handle, cow_new,
                                                           pl, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                           pl + STFS_META_FILE_BLOCKHEAD_BYTES, rcap,
                                                           (uint32_t)STFS_ST_PURPOSE_NORMAL, &wr);
                    }
                    if (prc != STFS_OK) {
                        stfs_meta_dbg_rs_fill_fail += 1ull;
                        stfs_meta_dbg_rs_fill_rc = (unsigned long long)(uint32_t)prc;
                        file_free_new_extent(ctx, cow_new, 1u);
                        cow_new = 0u;
                        stfs_meta_ctx_i(ctx)->work_used = plmark;
                        break;   /* 读/写失败：回退整链重排（不把探测错当致命错） */
                    }
                    stfs_meta_ctx_i(ctx)->work_used = plmark;   /* H-40：CoW 临时缓冲用完即归还工作区 */
                }
                file_map_emit_init(&ws->em, ctx);
                file_map_stream_init(&ws->map_st, ctx, old_head->map_blk, ob);
                for (;;) {
                    stfs_cluster_t rf = 0u;
                    uint32_t rl = 0u, has = 0u, take;
                    rc = file_map_stream_next(&ws->map_st, &rf, &rl, &has);
                    if (rc != STFS_OK) { pe_ok = 0; break; }
                    if (has == 0u || rl == 0u) { break; }
                    old_total += (uint64_t)rl;
                    if (base >= nb) { continue; }
                    take = rl;
                    if ((uint64_t)base + (uint64_t)take > (uint64_t)nb) {
                        take = nb - base;
                    }
                    if (file_run_is_hole(rf) != 0u) { has_hole = 1u; }
                    else { kept_data += take; }
                    /* 末块 CoW：把被替换位置的旧数据簇改指新簇（分段发射，保持 run 合并）。 */
                    if (cow_new != 0u && file_run_is_hole(rf) == 0u &&
                        (uint64_t)cow_blkidx >= (uint64_t)base &&
                        (uint64_t)cow_blkidx < (uint64_t)base + (uint64_t)take) {
                        uint32_t off = (uint32_t)((uint64_t)cow_blkidx - (uint64_t)base);
                        if (off > 0u) {
                            rc = file_map_emit_push(&ws->em, rf, off);
                            if (rc != STFS_OK) { pe_ok = 0; break; }
                        }
                        rc = file_map_emit_push(&ws->em, cow_new, 1u);
                        if (rc != STFS_OK) { pe_ok = 0; break; }
                        if (take > off + 1u) {
                            rc = file_map_emit_push(&ws->em, rf + (stfs_cluster_t)(off + 1u),
                                                    take - off - 1u);
                            if (rc != STFS_OK) { pe_ok = 0; break; }
                        }
                    } else {
                        rc = file_map_emit_push(&ws->em, rf, take);
                        if (rc != STFS_OK) { pe_ok = 0; break; }
                    }
                    base += take;
                }
                if (pe_ok != 0 && old_total != ob) { pe_ok = 0; }
                if (pe_ok != 0 && base != nb && nb <= (uint32_t)ob) { pe_ok = 0; }
                if (pe_ok != 0 && nb > (uint32_t)ob) {
                    has_hole = 1u;
                    rc = file_map_emit_push(&ws->em, (stfs_cluster_t)STFS_CLUSTER_NONE,
                                            nb - (uint32_t)ob);
                    if (rc != STFS_OK) { pe_ok = 0; }
                }
                stfs_meta_dbg_rs_ob = ob; stfs_meta_dbg_rs_nb = nb;
                if (pe_ok == 0) { stfs_meta_dbg_rs_pe_fail += 1ull; file_map_emit_abort(&ws->em, 0u); break; }
                rc = file_map_emit_finish(&ws->em, &map2);
                if (rc != STFS_OK) {
                    stfs_meta_dbg_rs_emit_rc = (unsigned long long)(uint32_t)rc;
                    file_map_emit_abort(&ws->em, 0u);
                    break;
                }
                map_done = 1u;
                if (stfs_meta_filehead_init(ws->fhbuf, (uint32_t)sizeof(ws->fhbuf)) == 0u) {
                    file_map_chain_release(ctx, map2, nb, 0u);
                    break;
                }
                {
                    uint32_t flags2 = (uint32_t)STFS_META_FILE_FLAG_LARGE |
                                      ((has_hole != 0u) ? (uint32_t)STFS_META_FILE_FLAG_SPARSE : 0u);
                    /* 块 0 被 CoW 替换时 first_blk 必须跟着指新簇（映射校验要求首段 = first_blk）。 */
                    filehead_put_fields(ws->fhbuf, flags2, 1u,
                                        (cow_new != 0u && cow_blkidx == 0u)
                                            ? cow_new : old_head->first_blk, nb);
                }
                file_wr_u64(ws->fhbuf + STFS_META_FILE_OFF_MAP_BLK, map2);
                file_wr_u32(ws->fhbuf + STFS_META_FILE_OFF_MAP_VERSION,
                            (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK);
                new_payload = ws->fhbuf;
                new_payload_len = STFS_META_FILEHEAD_BYTES;
                new_alloc = (uint64_t)kept_data * (uint64_t)ctx->ledger.cluster_size;
                new_reserved = 0u;
                new_first = (cow_new != 0u && cow_blkidx == 0u) ? cow_new : old_head->first_blk;
                new_count = nb;
                at->size_bytes = new_size;
                at->alloc_bytes = new_alloc;
                at->reserved_bytes = new_reserved;
                at->modified_ns = stfs_meta_now_ns(ctx);
                rc = stfs_meta_attrs_area_put_v1_any(pbuf + dh->attrs_off, dh->attrs_cap,
                                                     stfs_meta_attr_stride_for_version(dh->version),
                                                     slot->attrs_slot, at);
                if (rc != STFS_OK) {
                    file_map_chain_release(ctx, map2, nb, 0u);
                    break;
                }
                /* H-27 复审 P1①：本条提交仍要入队任务（UNDO_NEW_MAP + BLOCK_RANGE，CoW 时再加
                 * UNDO_NEW_EXTENT + EXTENT_OLD）⇒ 提交前做容量预检；表将满则先关旧组并强制本次同步。 */
                rc = file_cg_precommit(ctx, (cow_new != 0u && cow_old != 0u) ? 4u : 2u,
                                       &cg_saved, &cg_forced);
                if (rc == STFS_OK) {
                    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
                }
                if (rc == STFS_OK) {
                    rc = stfs_meta_txn_stage_write(volume, chunk_subj,
                                                   (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                                   (uint64_t)chunk_subj->a, 0u, 0u, pbuf, plen);
                }
                if (rc == STFS_OK) {
                    rc = stfs_meta_txn_stage_write(volume, &slot->subject,
                                                   (uint32_t)STFS_META_OBJ_FILE,
                                                   (uint64_t)slot->subject.a, 0u, 0u,
                                                   new_payload, new_payload_len);
                }
                if (rc == STFS_OK) {
                    rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, ws->subjects, &ac, NULL);
                }
                file_cg_precommit_end(ctx, cg_saved, cg_forced);
                if (rc != STFS_OK) {
                    if (txn != 0u) { (void)stfs_meta_txn_abort(volume, txn); }
                    file_map_chain_release(ctx, map2, nb, 0u);
                    if (cow_new != 0u) { file_free_new_extent(ctx, cow_new, 1u); cow_new = 0u; }
                    return rc;
                }
                /* 提交成功。H-27 复审：pending 组内登记四条退休/撤销任务：
                 * ① UNDO_NEW_MAP(map2, nb)：组回滚归还新映射链片块（P1②）；
                 * ② CoW 时 UNDO_NEW_EXTENT(cow_new,1)：组回滚归还新末块簇；
                 * ③ CoW 时 EXTENT_OLD(cow_old,1)：成功关闭 E 才退休被替换的旧末块簇；
                 * ④ BLOCK_RANGE(old_map, ob, nb, ob-1)：成功关闭 E 释放尾部旧数据（缩）与旧映射链。
                 * 预检已保证容量足够，push 不会溢出。 */
                if (stfs_meta_cg_pending(ctx) != 0u) {
                    (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_MAP,
                                                (uint64_t)map2, (uint64_t)nb, 0u, 0u);
                    if (cow_new != 0u && cow_old != 0u) {
                        (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_EXTENT,
                                                    (uint64_t)cow_new, 1u, 0u, 0u);
                        (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_EXTENT_OLD,
                                                    (uint64_t)cow_old, 1u, 0u, 0u);
                    }
                    (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_BLOCK_RANGE,
                                                (uint64_t)old_head->map_blk, (uint64_t)ob,
                                                (uint64_t)nb, (uint64_t)(ob - 1u));
                    stfs_meta_dbg_rs_ok += 1ull;
                    return STFS_OK;
                }
                if (new_size < old_size && map_done != 0u) {
                    uint32_t b2 = 0u;
                    file_map_stream_init(&ws->map_st, ctx, old_head->map_blk, ob);
                    for (;;) {
                        stfs_cluster_t rf = 0u;
                        uint32_t rl = 0u, has = 0u;
                        rc = file_map_stream_next(&ws->map_st, &rf, &rl, &has);
                        if (rc != STFS_OK || has == 0u || rl == 0u) { break; }
                        if (file_run_is_hole(rf) == 0u) {
                            if (b2 >= nb) {
                                file_free_old_extent(ctx, rf, rl);
                            } else if ((uint64_t)b2 + (uint64_t)rl > (uint64_t)nb) {
                                uint32_t drop0 = nb - b2;
                                file_free_old_extent(ctx, rf + (stfs_cluster_t)drop0, rl - drop0);
                            }
                        }
                        b2 += rl;
                        if (b2 >= ob) { break; }
                    }
                }
                if (cow_old != 0u) {
                    file_free_old_extent(ctx, cow_old, 1u);
                }
                file_map_release_map_only(ctx, old_head->map_blk, ob);
                stfs_meta_dbg_rs_ok += 1ull;
                return STFS_OK;
            } while (0);
            /* 回退整链重排（或预检/CoW 分配失败）：释放本次已建的 CoW 新簇；旧簇/旧版本一丝未动。 */
            if (cow_new != 0u) {
                file_free_new_extent(ctx, cow_new, 1u);
                cow_new = 0u;
            }
        }
    }


    /*
     * ★2026-12-21（稀疏追加不再每笔整链重排）：追加快路现在同时接管 NONE / PRESERVE / CREATE
     *   三档（见 file_append_fast_impl 头注释）：PRESERVE 照抄旧洞；CREATE 对写区间内全零的新块
     *   记洞不分配。触发判据（纯追加）在快路入口自判；不适用则 applied=0 原路回退整链重排。
     */
    if (write_len > 0u && write_off == old_size && new_size > old_size &&
        write_len <= (UINT64_MAX - old_size)) {
        rc = file_append_fast(volume, slot, new_size, old_size, write_off, write_base, write_len,
                              old_head, pbuf, plen, dh, chunk_subj, at, hole_mode, &applied, NULL);
    }
#if STFS_META_OW_FAST
    /* ★task-203 + 2026-12-21（BIGFILE GUI 定因）：覆盖写快路对**洞文件**同样适用
     *   （FILE_HOLE_PRESERVE：EOF 预分配/洞上写；map_build 保洞段，写到的洞块实体化）。
     *   以前整段被 `hole_mode == NONE` 门挡住 ⇒ 预分配大文件每写 1MiB 都走整链重排 O(N²)：
     *   实测 8.85GiB 目标写 150 次就累计分配/释放 ~11GiB、150MiB/40min。
     *   ★2026-12-21：FILE_HOLE_CREATE 也走覆盖快路（写后整块全零可判者记洞、不分配；
     *   原数据块改洞在提交后释放）。三档洞模式都不再每笔整链重排。 */
    if (applied == 0u && rc == STFS_OK && write_len > 0u && new_size == old_size &&
        (hole_mode == (uint32_t)FILE_HOLE_NONE || hole_mode == (uint32_t)FILE_HOLE_PRESERVE ||
         hole_mode == (uint32_t)FILE_HOLE_CREATE)) {
        rc = file_overwrite_fast(volume, slot, new_size, old_size, write_off, write_base,
                                 write_len, old_payload, old_payload_len, old_head, pbuf,
                                 plen, dh, chunk_subj, at, hole_mode, &applied, NULL);
    }
#endif
#ifdef STFS_META_TRACE_CORRUPT
    (void)fprintf(stderr, "[DISPATCH] fast-rc rc=%d applied=%u\n", (int)rc, (unsigned)applied);
#endif
    /* ★2026-12-03 只读取证：看清「有多少批走了追加快路、多少批退回整链重排」。
     *   为什么需要：③d 的读数只会说「随规模变慢」，但慢在"快路没生效"还是"慢在别处"，
     *   黑盒计时判不出来（今天已经因此混淆过一次 ⇒ 64×1MiB 那个 28× 不能当证据）。
     *   本库是 freestanding（无 stdio/getenv）⇒ 只用全局计数，由宿主工具 stfs_use 打印。 */
    if (applied != 0u) {
        g_stfs_dbg_fast_applied++;
    } else {
        g_stfs_dbg_fast_fallback++;
    }
    if (applied != 0u) {
        return rc;
    }
    /*
     * ★ 三分法（Lead 2026-11-13 裁定）：applied == 0 **不许**吞掉真失败。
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
     * 良性退让**白名单**（Lead 2026-11-13 裁定，替代"除 NO_SPACE 外全上浮"）：
     *   · 资源 / 适用性类 ⇒ **换个路径就能做、语义不变**：OK / NO_SPACE / BUFFER_TOO_SMALL
     *     （BUFFER_TOO_SMALL = 工作区或 staging 不够；回退路径不需要 staging，能写成 ⇒ 该退让）；
     *   · 数据事实类 ⇒ **换路只会写出第二份真相**：CORRUPT / INTEGRITY_UNCERTAIN ⇒ 必须上浮；
     *   · 未知错误 ⇒ fail-closed 上浮（方向正确的兜底）。
     */
    if (rc != STFS_OK && rc != STFS_ERR_NO_SPACE && rc != STFS_ERR_BUFFER_TOO_SMALL) {
        return rc;
    }
    /* 旧内容读取：**唯一**分派点（成员档按 pack 行表定位；其余形制等价于原 file_reader_init） */
    stfs_debug_site = "relayout-rd";
    rc = file_reader_init_any(ctx, old_payload, old_payload_len, old_head,
                             (uint64_t)slot->subject.a, old_size, &ws->rd);
    if (rc != STFS_OK) {
        return rc;
    }
    if (new_size <= (uint64_t)STFS_META_FILE_PAYLOAD_DATA_BYTES) {
        /* ---- 布局 A：载荷内（§5.14.1 第 1 条，`first_blk` 保留为 0）---- */
        uint64_t lim = (old_size < new_size) ? old_size : new_size;
        uint64_t p = 0u;

        while (p < lim) {
            uint8_t *chunk = ws->chunk;
            uint32_t take = (uint32_t)((lim - p > (uint64_t)sizeof(ws->chunk))
                                           ? (uint64_t)sizeof(ws->chunk)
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
#ifdef STFS_DBG_IO_BANDS
        { extern unsigned long long g_stfs_dbg_reads; g_stfs_dbg_cw_before = g_stfs_dbg_reads; }
#endif
        stfs_debug_site = "layout-b";
        file_chain_seg_log_init(&ws->map_log, ctx);
        rc = file_chain_write(ctx, new_size, write_off, write_base, write_len, old_size, hole_mode,
                              &ws->rd, &new_first, &new_chain_blocks, &ws->map_log, &ws->cw);
        if (rc != STFS_OK) {
            return rc;   /* `file_chain_write` 已把自己申请过的数据簇全部归还 */
        }
#ifdef STFS_DBG_IO_BANDS
        { extern unsigned long long g_stfs_dbg_reads; g_stfs_dbg_cw_reads += (g_stfs_dbg_reads - g_stfs_dbg_cw_before); }
#endif
        /*
         * ★2026-12-21（拆 256 段内存墙）：段表输出改为工作区的**块序段日志**，这里直接流式喂给
         *   唯一映射发射器（邻接合并由发射器按同一规则做：洞+洞 / 数据物理紧邻）。
         *   段数只受调用方工作区内存限制，不再有 256 段数组 / 超限堆数组分支。
         */
        stfs_debug_site = "map-emit";
        file_map_emit_init(&ws->em, ctx);
        {
            file_chain_seg_cursor_t segc;
            stfs_cluster_t sf = 0u;
            uint32_t sc = 0u;
            uint64_t data_blocks = 0u;
            uint32_t has_hole = 0u;
            uint64_t wsnap;

            file_chain_seg_cursor_init(&segc, &ws->map_log);
            while (file_chain_seg_cursor_next(&segc, &sf, &sc) != 0u) {
                if (file_run_is_hole(sf) != 0u) { has_hole = 1u; }
                else { data_blocks += (uint64_t)sc; }
                rc = file_map_emit_push(&ws->em, sf, sc);
                if (rc != STFS_OK) { goto layout_b_fail_emit; }
            }
            wsnap = g_stfs_dbg_wb_of(ctx);   /* task-67 C：重排路径的映射发射也入 map 桶 */
            rc = file_map_emit_finish(&ws->em, &map_blk);
            g_stfs_dbg_wb_map += g_stfs_dbg_wb_of(ctx) - wsnap;
            if (rc != STFS_OK) { goto layout_b_fail_emit; }
            stfs_debug_site = "map-fin";
            if (stfs_meta_filehead_init(ws->fhbuf, (uint32_t)sizeof(ws->fhbuf)) == 0u) {
                rc = STFS_ERR_NO_SPACE;
                goto layout_b_fail_emit;
            }
            {
                uint32_t flags2 = (uint32_t)STFS_META_FILE_FLAG_LARGE |
                                  ((has_hole != 0u) ? (uint32_t)STFS_META_FILE_FLAG_SPARSE : 0u);

                filehead_put_fields(ws->fhbuf, flags2, 1u, new_first, new_chain_blocks);
            }
            file_wr_u64(ws->fhbuf + STFS_META_FILE_OFF_MAP_BLK, map_blk);
            file_wr_u32(ws->fhbuf + STFS_META_FILE_OFF_MAP_VERSION,
                        (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK);
            new_alloc = data_blocks * (uint64_t)ctx->ledger.cluster_size;
            new_payload = ws->fhbuf;
            new_payload_len = STFS_META_FILEHEAD_BYTES;
            stfs_debug_mapseg_n = (unsigned)ws->map_log.total;
            stfs_debug_mapseg_branch = 0u;
            goto layout_b_done;
layout_b_fail_emit:
            file_map_emit_abort(&ws->em, 0u);
            map_blk = 0u;
            file_extent_log_release_all(&ws->cw.alloc);
            return rc;
layout_b_done:
            ;
        }
        new_count = new_chain_blocks;
        new_reserved = 0u;                    /* 预留分档归包 70；本层不假装有预留 */
    }
    (void)new_count;

    /* 属性记录（权威）与数据**同一事务**提交（审计 §5.14.1 第 3 条）。 */
    stfs_debug_site = "attr-put";
    at->size_bytes = new_size;
    at->alloc_bytes = new_alloc;
    at->reserved_bytes = new_reserved;
    at->modified_ns = stfs_meta_now_ns(ctx);
    rc = stfs_meta_attrs_area_put_v1_any(pbuf + dh->attrs_off, dh->attrs_cap,
                                      stfs_meta_attr_stride_for_version(dh->version),
                                      slot->attrs_slot, at);
    if (rc != STFS_OK) {
        if (new_chain_blocks != 0u) {
            if (map_blk != 0u) {
                /* 只归还片块（`free_runs = 0`：新数据簇由下一行按原始段表归还 ✓） */
                file_map_chain_release(ctx, map_blk, (uint64_t)new_chain_blocks, 0u);
                map_blk = 0u;
            }
            file_extent_log_release_all(&ws->cw.alloc);
        }
        return rc;
    }
    stfs_debug_site = "txn-begin";
    rc = file_cg_precommit(ctx, ws->cw.alloc.total + 3u, &cg_saved, &cg_forced);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    }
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
    stfs_debug_site = "txn-commit";
    rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, ws->subjects, &ac, NULL);
    }
    file_cg_precommit_end(ctx, cg_saved, cg_forced);
    if (rc == STFS_OK) { stfs_debug_site = "txn-done"; }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        if (new_chain_blocks != 0u) {
            /* 未提交 ⇒ 新链与它刚写的映射**链**都无人引用，原地回收（零可见状态改变） */
            if (map_blk != 0u) {
                /* 只归还片块（`free_runs = 0`：新数据簇由下一行按原始段表归还 ✓） */
                file_map_chain_release(ctx, map_blk, (uint64_t)new_chain_blocks, 0u);
                map_blk = 0u;
            }
            file_extent_log_release_all(&ws->cw.alloc);
        }
        return rc;
    }
    /* H-27：pending 组内登记本次新分配的数据段 + 新映射链供回滚撤销（成功关闭丢弃、回滚归还）。 */
    if (stfs_meta_cg_pending(ctx) != 0u) {
        file_cg_undo_extents(ctx, &ws->cw.alloc);
        if (new_chain_blocks != 0u && map_blk != 0u) {
            (void)stfs_meta_cg_rel_push(ctx, STFS_META_CG_REL_UNDO_NEW_MAP,
                                        (uint64_t)map_blk, (uint64_t)new_chain_blocks, 0u, 0u);
        }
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
    } else if (old_head->map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
        /*
         * ★task-236a：旧 map3 的回收 = CKI4 数据段 + 表段（数据先、表后）。
         *   info 来自 init 时整表校验过的 reader（mode 4）⇒ 提交后不重读盘、无第二个失败窗口。
         */
        if (ws->rd.cm_on != 0u) {
            file_cm_release_old(ctx, old_head->map_blk, &ws->rd.cm);
        }
    } else if (old_head->map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK &&
               old_head->map_blk != 0u) {
        /*
         * ★ I4（稀疏）：释放判据从"有链首（first_blk != 0）"改成"**有映射块**" ——
         *   整文件是洞时 `first_blk == STFS_CLUSTER_NONE`（不是 0），旧条件刚好也能放行；
         *   但判据挂在"链首"上会让"链首恰好是 NONE"这种合法形态读起来像例外。
         *   位置真相在映射里（P1）：有映射块就有东西要还（映射片块 + 其中的**数据**段；
         *   洞段由 `file_map_chain_release()` 跳过，绝不拿 NONE 去调 free）。
         */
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
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (file_pack_dissolve_member_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = file_pack_dissolve_member_impl(volume, dir_subject, file_subject, data_len, old_pack, ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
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
    rc = stfs_meta_subject_read_core(volume, file_subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &gotf, &gen);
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
    rc = file_data_relayout(volume, &slot, at.size_bytes, at.size_bytes, 0u, NULL, 0u, 0u, ws->fbuf,
                            gotf, &fh, ws->cbuf, pgot, &dh, &chunk_subj, &at);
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
    /* H-27：撤出后整包重建含多次提交 + 旧包 release_cooled ⇒ 强制同步 D/E（先关已有 pending 组）。 */
    {
        uint32_t saved_suspend = 0u;
        stfs_status_t brc = file_cg_force_sync_begin(work_ctx, &saved_suspend);
        if (brc != STFS_OK) {
            file_cg_force_sync_end(work_ctx, saved_suspend);
            return brc;
        }
        mark = stfs_meta_ctx_i(work_ctx)->work_used;
        ws = (file_pack_after_evict_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
        if (ws == NULL) {
            file_cg_force_sync_end(work_ctx, saved_suspend);
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        result = file_pack_after_evict_impl(volume, dir_subject, old_pack, evicted_file_id, ws);
        stfs_meta_ctx_i(work_ctx)->work_used = mark;
        file_cg_force_sync_end(work_ctx, saved_suspend);
        return result;
    }
}

static stfs_status_t file_pack_after_evict_impl(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                           stfs_cluster_t old_pack, uint64_t evicted_file_id, file_pack_after_evict_work_t *ws)
{
    stfs_meta_context_t  *ctx = stfs_meta_ctx_of(volume);



    /*
     * ★ 行区快照（本函数的**必需**缓冲，不是优化）：枚举循环里每一次
     *   `stfs_meta_subject_read_core()`（以及它内部的 `stfs_meta_object_load()`）都会把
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
        rc = stfs_meta_subject_read_core(volume, &subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &gotf, &gen);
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
            rc = stfs_meta_subject_read_core(volume, &ws->live[i].subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf),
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
    wmark = stfs_meta_ctx_i(wctx)->release_op_depth;
    stfs_meta_release_enter(wctx);
    rrc = file_truncate_impl(volume, handle, size, affected, affected_count);
    stfs_meta_release_exit(wctx);
    if (stfs_meta_ctx_i(wctx)->release_op_depth != wmark) {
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
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (stfs_meta_file_truncate_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    result = stfs_meta_file_truncate_impl(volume, handle, size, affected, affected_count, ws);
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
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
    {
        stfs_meta_handle_slot_t *ts0 = stfs_meta_slot_of(handle, volume);
        if (ts0 != NULL && ts0->kind == STFS_META_SLOT_FILE) {
            file_rd_cache_drop(ctx, ts0);
            stfs_pred_invalidate_subject(ctx, &ts0->subject);
        }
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
    rc = stfs_meta_subject_read_core(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, NULL);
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
    /* 截断目标不得超过卷容量：纯扩走洞映射时不分配簇，若不在这里拦，超大尺寸会被当成
     * 稀疏 EOF 静默成功（use_e2e 10.2c 负对照：999999999 字节必须 NO_SPACE）。 */
    if (ctx->ledger.cluster_size != 0u &&
        (uint64_t)ctx->storage.cluster_count > 0u &&
        size > (uint64_t)ctx->storage.cluster_count * (uint64_t)ctx->ledger.cluster_size) {
        return STFS_ERR_NO_SPACE;
    }
    uint64_t usn_old_size = at.size_bytes;   /* relayout 会把新尺寸写回 at ⇒ 先存旧值（USN 原因用） */
    rc = file_data_relayout(volume, slot, size, at.size_bytes, 0u, NULL, 0u, 0u, ws->fbuf, got, &fh,
                            pbuf, pgot, &dh, &chunk_subj, &at);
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
    /* I7：变更流（提交成功；缩 = TRUNCATION，扩 = DATA_EXTEND）。 */
    stfs_meta_usn_note(ctx,
                       (size < usn_old_size) ? STFS_META_USN_REASON_DATA_TRUNCATION
                                             : STFS_META_USN_REASON_DATA_EXTEND,
                       (uint64_t)slot->subject.a,
                       (slot->has_parent != 0u) ? (uint64_t)slot->parent.a : 0u, NULL, 0u);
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
                                   stfs_write_result_t *out, stfs_meta_file_write_work_t *ws,
                                   uint64_t *out_old_size, uint64_t *out_new_size);

extern unsigned long long g_stfs_dbg_wcwin_gap;   /* cow.c 定义（只增观测） */
extern unsigned long long g_stfs_dbg_wcwin_quick;

/* P1-1：写尾统一预测钩子（legacy 写包装尾与 prep commit 成功分支共用）。
 *   on_write_ok（含 WrPred 接线）与 app_on_write_ok 不需要数据指针；内容捷径用调用方给出的
 *   note_base/note_off/note_len（legacy=写缓冲；prep=token 中最多 8 页快照），无指针则只做前两项。 */
static void file_pred_write_tail(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *wslot,
                                 uint64_t off, uint32_t wlen, uint64_t old_size, uint64_t new_size,
                                 const uint8_t *note_base, uint64_t note_off, uint32_t note_len)
{
    if (ctx == NULL || wslot == NULL || wslot->kind != STFS_META_SLOT_FILE || wlen == 0u) { return; }
    stfs_pred_on_write_ok(ctx, wslot, off, note_base, wlen, old_size, new_size);
    stfs_pred_app_on_write_ok(ctx, wslot, off, wlen, old_size, new_size);
    if (note_base != NULL && note_len != 0u) {
        file_content_note_write(ctx, wslot, note_off, note_base, note_len, new_size);
    }
}

stfs_status_t stfs_meta_file_write(stfs_handle_t volume, const stfs_write_options_t *opts,
                                   stfs_write_result_t *out)
{
    stfs_meta_context_t *work_ctx;
    stfs_meta_file_write_work_t *ws;
    uint32_t mark;
    uint32_t window_open = 0u;   /* ★task-127：整笔文件写的**外层**提交窗口 */
    stfs_meta_handle_slot_t *wslot = NULL;
    file_rd_meta_t *wrdc = NULL;
    uint8_t *wdbuf = NULL;   /* F1：仅前 8 槽有 256K 数据窗；第 9+ 槽写后不 patch dbuf */
    uint32_t wprev_valid = 0u, wprev_rd = 0u, wprev_dbuf = 0u, wcache_ok = 0u;
    uint64_t wprev_size = 0u;
    uint64_t wimpl_old_size = 0u, wimpl_new_size = 0u;   /* task-272：write_impl 回报的真实写前/写后尺寸 */
    uint32_t wprev_chain = 0u;   /* H-04：写前 dbuf 来自上一次已 patch 的写（写→写串联） */
    uint32_t wprev_block = 0u;   /* H-13：写前已确认当前版本是 BLOCK（不依赖写后陈旧的 wrdc->fh） */
    stfs_status_t result;
    work_ctx = stfs_meta_ctx_of(volume);
    if (work_ctx == NULL) return STFS_ERR_INVALID_HANDLE;
    mark = stfs_meta_ctx_i(work_ctx)->work_used;
    ws = (stfs_meta_file_write_work_t *)stfs_meta_work_acquire(work_ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) return STFS_ERR_BUFFER_TOO_SMALL;
    /*
     * ★task-127（判据② 第二半）：**整笔写的窗口**。
     *
     * 实测（2026-12-16）：1 MiB putpat 的 17 次设备写里还有 7 次是"数据簇块头 + 同簇重写"
     * 这种与数据量无关的固定小写，它们发生在提交**之外**（数据阶段）——只包住提交够不着。
     *
     * 为什么它们也能等：新数据簇/新块头此刻**没有任何已提交指针指向**（簇号要到提交点才
     * 进总账）⇒ "先攒、后一次下发"不改变任何已提交版本的可读性。落盘点只有三处：提交前
     * 屏障（C2 的 `stfs_st_flush` 先排空窗口）、任何读（`stfs_st_sector_read` 先排空）、
     * 本函数返回前。⇒ 凡被提交点指向的内容，都在屏障之前进了设备（与改前同一条顺序）。
     *
     * 嵌套：本层是**外层**；`stfs_meta_edit_commit` 的 begin/end 是内层（只加/减深度，
     * 不落盘）。开关关 / 簇工作区只有 1 簇 ⇒ `begin` 不生效，这里一个字节都不缓冲。
     */
    if (stfs_st_write_window_begin(work_ctx->storage_handle) == STFS_OK) {
        window_open = (uint32_t)stfs_st_write_window_active(work_ctx->storage_handle);
    }
#ifdef STFS_DBG_IO_BANDS
    { extern unsigned long long g_stfs_dbg_reads, g_stfs_dbg_bytes_total; g_stfs_dbg_wr_before = g_stfs_dbg_reads; g_stfs_dbg_wr_bytes_before = g_stfs_dbg_bytes_total; }
#endif
    if (opts != NULL) {
        wslot = stfs_meta_slot_of(opts->handle, volume);
        if (wslot != NULL && wslot->kind == STFS_META_SLOT_FILE) {
            stfs_pred_invalidate_subject(work_ctx, &wslot->subject);
            wrdc = file_rd_cache_get(work_ctx, wslot);
            wdbuf = file_rd_dbuf_of(work_ctx, wslot);
            if (wrdc != NULL) {
                wprev_valid = wrdc->valid;
                wprev_rd = wrdc->rd_valid;
                wprev_dbuf = (wdbuf != NULL && wrdc->dbuf_valid != 0u && wrdc->dbuf_len != 0u) ? 1u : 0u;
                wprev_size = wrdc->at.size_bytes;
                wcache_ok = (file_rd_cache_hit(wrdc, work_ctx, wslot) != 0) ? 1u : 0u;
                if (wcache_ok != 0u) {
                    wprev_block = (wrdc->fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK)
                                      ? 1u : 0u;
                }
                /* H-13 负例取证钩子（默认关闭；测试设一次即自动清零）。 */
                if (g_stfs_dbg_dbuf_forge != 0u) {
                    if (wprev_valid == 0u && wprev_dbuf != 0u &&
                        wrdc->dbuf_patch_valid != 0u) {
                        if (g_stfs_dbg_dbuf_forge == 1u) {
                            wrdc->at.size_bytes = wrdc->dbuf_patch_size + 1ull;
                        } else if (g_stfs_dbg_dbuf_forge == 2u) {
                            wrdc->dbuf_patch_size = 0ull;
                        }
                    }
                    g_stfs_dbg_dbuf_forge = 0u;
                }
                /* H-04（task-22）wire：上一次写成功 patch 后 valid/rd_valid 被清 0（元数据待下次
                 * 读重建），但 dbuf 里是该提交后的**当前**数据且等长覆盖不改 size。若
                 * dbuf_patch 标签（txn/epoch/gen/subject/BLOCK/size）全部仍对得上 ⇒ 这次写可
                 * 继续在同一窗口 patch（写→写串联；读后的连续覆写不再每笔丢 dbuf）。
                 * H-13：显式要求 dbuf_patch_size != 0 且与当前 at.size_bytes 交叉核对（size 是
                 * 唯一能防「标签未变但尺寸已漂」的门）；BLOCK 不再读写后已陈旧的 wrdc->fh，
                 * 改由 dbuf_patch_block==1（上次成功 patch 时的 BLOCK 结论）给出。
                 * 任何别的句柄/操作改了文件都会推进 txn/epoch/gen 或使 subject 变化 ⇒ 标签
                 * 不等，回退到旧行为（不 patch、写后丢弃 dbuf）。纯写冷循环没有旧 dbuf 可利用，
                 * 此时 DbufPatchN 本来就是 0（不是漏接）。 */
                if (wprev_valid == 0u && wprev_dbuf != 0u && wrdc->dbuf_patch_valid != 0u &&
                    wrdc->dbuf_patch_block == 1u &&
                    wrdc->dbuf_patch_size != 0u &&
                    wrdc->dbuf_patch_size == wrdc->at.size_bytes &&
                    wrdc->dbuf_patch_txn == work_ctx->ledger.txn_id &&
                    wrdc->dbuf_patch_epoch == stfs_meta_ctx_i(work_ctx)->cache_epoch &&
                    wrdc->dbuf_patch_gen == wslot->generation &&
                    file_rd_subject_eq(&wrdc->dbuf_patch_subject, &wslot->subject) != 0) {
                    wprev_chain = 1u;
                    wprev_valid = 1u;
                    wcache_ok = 1u;
                    wprev_block = 1u;   /* dbuf_patch_block==1 已保证上次成功 patch 的是 BLOCK 版本 */
                    wprev_size = wrdc->dbuf_patch_size;
                }
                /* 写期间元数据缓存不可用；dbuf 暂留，写成功后再决定 patch 或丢弃。 */
                wrdc->valid = 0u;
                wrdc->rd_valid = 0u;
            }
        }
    }
    result = stfs_meta_file_write_impl(volume, opts, out, ws, &wimpl_old_size, &wimpl_new_size);
    if (window_open != 0u) {
        uint32_t wgap = 0u;
        uint32_t wquick = 0u;
        stfs_status_t wrc = stfs_st_write_window_end(work_ctx->storage_handle, &wgap, &wquick);

        if (wgap != 0u) { g_stfs_dbg_wcwin_gap += 1ull; }
        if (wquick != 0u) { g_stfs_dbg_wcwin_quick += 1ull; }
        /* 写已发生但落盘失败：调用方看到的是成功时才翻红（真失败不许被盖住）。 */
        if (result == STFS_OK && wrc != STFS_OK) {
            result = wrc;
        }
    }
    /* R2 写后 patch（store-forwarding）：仅等长覆盖 + BLOCK + 写前缓存命中 + 写窗覆盖
     * 整个写入区间时保留 dbuf 字节并 patch；否则丢弃。元数据一律置无效，下次读重建。 */
    if (wrdc != NULL) {
        if (result == STFS_OK && wslot != NULL && opts != NULL && opts->base != NULL &&
            opts->segment_count == 1u && opts->segments != NULL &&
            opts->segments[0].offset == 0u && out != NULL &&
            wprev_valid != 0u && wcache_ok != 0u && wprev_dbuf != 0u &&
            wdbuf != NULL && wprev_block != 0u &&
            opts->offset <= UINT64_MAX - (uint64_t)out->bytes_written &&
            opts->offset + (uint64_t)out->bytes_written <= wprev_size &&
            out->bytes_written != 0u &&
            opts->offset >= wrdc->dbuf_off &&
            (uint64_t)wrdc->dbuf_len >=
                (opts->offset - wrdc->dbuf_off) + (uint64_t)out->bytes_written) {
            memcpy(wdbuf + (size_t)(opts->offset - wrdc->dbuf_off), opts->base,
                   (size_t)out->bytes_written);
            wrdc->dbuf_patch_valid = 1u;
            wrdc->dbuf_patch_block = 1u;
            wrdc->dbuf_patch_txn = work_ctx->ledger.txn_id;
            wrdc->dbuf_patch_epoch = stfs_meta_ctx_i(work_ctx)->cache_epoch;
            wrdc->dbuf_patch_size = wprev_size;
            wrdc->dbuf_patch_gen = wslot->generation;
            wrdc->dbuf_patch_subject = wslot->subject;
            wrdc->dbuf_valid = 1u;
            wrdc->valid = 0u;
            wrdc->rd_valid = 0u;
            /* H-13：写后 fh/at 只在 valid==1 时可信；本提交已换掉数据/映射，旧 fh.map_blk 与
             * 旧 at 字段全部作废（不再留着让后续路径误用 BLOCK 判断）。size 等长覆盖未变，
             * 单独同步 at.size_bytes 供下一笔串联的 cross-check；其余清零。下次读重建。 */
            memset(&wrdc->at, 0, sizeof(wrdc->at));
            wrdc->at.size_bytes = wprev_size;
            memset(&wrdc->fh, 0, sizeof(wrdc->fh));
            stfs_meta_dbg_dbuf_patch += 1ull;
        } else if (result == STFS_OK) {
            wrdc->dbuf_valid = 0u;
            wrdc->dbuf_patch_valid = 0u;
            wrdc->valid = 0u;
            wrdc->rd_valid = 0u;
            memset(&wrdc->at, 0, sizeof(wrdc->at));
            memset(&wrdc->fh, 0, sizeof(wrdc->fh));
        } else {
            /* 串联态下 wprev_valid 被临时抬成 1 仅为让 patch 判定通过；写失败时真实
             * metadata 缓存原本并不有效，必须还原成无效（否则下次读会拿旧 fbuf 元数据）。 */
            wrdc->valid = (wprev_chain != 0u) ? 0u : wprev_valid;
            wrdc->rd_valid = wprev_rd;
            if (wrdc->dbuf_valid != 0u && wrdc->dbuf_len != 0u) {
                g_stfs_dbg_dbuf_fail_keep++;
            }
        }
    }
#ifdef STFS_DBG_IO_BANDS
    { extern unsigned long long g_stfs_dbg_reads;
      if (g_stfs_dbg_batch_n < 256u) {
          extern unsigned long long g_stfs_dbg_bytes_total;
          g_stfs_dbg_batch_reads[g_stfs_dbg_batch_n] = g_stfs_dbg_reads - g_stfs_dbg_wr_before;
          g_stfs_dbg_batch_bytes[g_stfs_dbg_batch_n] = g_stfs_dbg_bytes_total - g_stfs_dbg_wr_bytes_before;
          g_stfs_dbg_batch_n++;
      } }
#endif
    /*
     * ★task-252：压缩待压作业的**自动入队触发点** —— 只有「成功写」才入队（本包装是唯一写入点，
     *   不在上层/驱动再撒第二个生产者：PUSH 调用点全仓只此一处）。
     *   入队量 = 本次写入跨度覆盖的 4 KiB 逻辑页数（页粒度 = 压缩页粒度；用 >>12 写，免得 4096 落成
     *   几何换算形状）；读 / 截断 / 失败的写都不入队。
     *   队列是进程级内存态**调度账**（docs/COMPRESS-QUEUE-POLICY-2026-12-20.md）：挂载成功清一次、
     *   掉电丢的只是一轮空闲压缩窗口 —— 数据不丢，重写即重新入队。
     */
    if (result == STFS_OK && opts != NULL) {
        uint64_t wb = (out != NULL) ? (uint64_t)out->bytes_written : 0ull;
        if (wb > 0u) {
            uint64_t np = ((opts->offset + wb - 1ull) >> 12) - (opts->offset >> 12) + 1ull;
            if (np > 0xFFFFFFFFull) { np = 0xFFFFFFFFull; }
            (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, (uint32_t)np);
        }
    }
    if (result == STFS_OK && opts != NULL && wslot != NULL && out != NULL && out->bytes_written > 0u) {
        uint64_t nsz;
        uint64_t osz;
        uint32_t wlen = (out->bytes_written > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)out->bytes_written;
        /* task-272：用 write_impl 回报的真实 old/new size（含已有大文件的 4K/8K 页覆写：new_size=原文件大小）。
         *   旧写法在 wcache_ok==0（新句柄）时拿 offset+len 近似，4K 覆写 64K 文件记成 4096 → 读侧 P1 的
         *   ent.size==at->size_bytes 校验恒拒绝；只靠写前缓存命中（wcache_ok!=0）才能拿到旧尺寸。
         *   write_impl 未回报（不应发生：非空写成功必填）才退回 offset+len 且旧尺寸取缓存已知值/0（保守）。 */
        if (wimpl_new_size != 0u) {
            nsz = wimpl_new_size;
            osz = wimpl_old_size;
            if (nsz < opts->offset + out->bytes_written) { nsz = opts->offset + out->bytes_written; }
        } else {
            nsz = opts->offset + out->bytes_written;
            osz = (wcache_ok != 0u) ? wprev_size : 0u;
            if (wcache_ok != 0u && nsz < wprev_size) { nsz = wprev_size; }
        }
        file_pred_write_tail(work_ctx, wslot, opts->offset, wlen, osz, nsz,
                             opts->base,
                             (opts->segment_count == 1u && opts->segments != NULL) ? opts->offset : 0u,
                             (opts->segment_count == 1u && opts->segments != NULL) ? wlen : 0u);
    }
    stfs_meta_ctx_i(work_ctx)->work_used = mark;
    return result;
}

static stfs_status_t stfs_meta_file_write_impl(stfs_handle_t volume, const stfs_write_options_t *opts,
                                   stfs_write_result_t *out, stfs_meta_file_write_work_t *ws,
                                   uint64_t *out_old_size, uint64_t *out_new_size)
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
    stfs_pred_decision_t pred_dec;
    stfs_status_t rc;

#ifdef STFS_META_TRACE_CORRUPT
    /* ★ 入口打点（Lead 2026-11-13）：用来区分「没走到 write_impl」与「走到了但中途 return」。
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
#if STFS_META_CAP_GATE
    /*
     * ★能力闸门（2026-12-14 立；**2026-12-15 I4 引擎落地后放行**）：`sparse = 1` 要的是
     *   「全零区段按**空洞**记账、不分配簇」。
     *
     * 沿革（两行都要留着，它是这条判据的因果）：
     *   · 2026-12-14：洞引擎还不存在（位 26 不宣称）⇒ 这里**拒**（`NOT_SUPPORTED`，
     *     一个字节都不写）。「静默忽略」比「明确拒绝」坏：旧行为照常写零、照常分配簇，
     *     调用方却以为洞已经生效（`stfs_write_result_t` 没有可回填字段）。
     *   · 2026-12-15：洞引擎落地（判零 + 洞段 + 读补 0 + 记账；位 26 在
     *     `STFS_META_IMPL_CAPS_BASE` 里置位）⇒ 这里**放行**，`opts->sparse` 被读成
     *     `FILE_HOLE_CREATE` 交给 `file_data_relayout()`（判零的唯一实现）。
     *
     * 闸门**保留**而不是删掉：它是"位没宣称就不许假装做了"的保险——谁哪天把位 26 降回 0，
     * 这条会立刻把 `sparse = 1` 变回 `NOT_SUPPORTED`（而不是又静默写满簇）。
     */
    if (opts->sparse != 0u) {
        uint64_t caps = 0u;

        if (stfs_meta_impl_caps(&caps) != STFS_OK ||
            (caps & (uint64_t)STFS_CAP_SPARSE_FILES) == 0u) {
            return STFS_ERR_NOT_SUPPORTED;
        }
    }
#endif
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
    /* ★ v1.31.1（任务 158）：**写是强制的** —— 请求区间与别人的任何一把锁相交 ⇒ 整次拒绝（-84）。
     * 写比读更严：共享锁挡写（共享锁的语义就是"我在读，别人别写"），独占锁当然也挡。
     * 位置：`len` 求出之后、任何分配/写盘之前（拒绝时一个字节都没动）。 */
    rc = stfs_meta_file_lock_check(volume, opts->handle, opts->offset, len, 1u);
    if (rc != STFS_OK) {
        return rc;
    }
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
    if (len == 0u) {
        /* 零长度写 = no-op：不得把 offset>EOF 变成稀疏扩容（改 size/USN/quota/簇分配）。
         * 入参校验/句柄/锁检查仍在上方完成；这里直接回填"写了 0 字节"的完整结果。 */
        out->struct_size = (uint32_t)sizeof(*out);
        out->migrated = 0u;
        out->bytes_written = 0u;
        out->deferred_pending = 0u;
        out->new_subject = slot->subject;
        out->affected_count = 0u;
        out->reserved0 = 0u;
        out->affected = NULL;
        return STFS_OK;
    }
    /* task-10 P2：写流访问事件（仅训练 detector；写侧预取恒不发起）。 */
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_STREAM) != 0) {
        uint32_t plen = (len > (uint64_t)0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)len;
        stfs_pred_on_access(ctx, slot, 1u, opts->offset, plen, opts->offset + len, &pred_dec);
    }
    if (ctx->obj_scratch == NULL || ctx->obj_scratch_bytes < STFS_META_FILE_PAYLOAD_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    /* 取旧文件载荷（**局部缓冲**：obj_scratch 稍后要装父目录载荷） */
    memset(ws->fbuf, 0, sizeof(ws->fbuf));
    rc = stfs_meta_subject_read_core(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf), &got, NULL);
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
    /* 配额：写会让文件**增长**时，先过硬限制闸门（动作点 = 新尺寸已算出、任何分配之前）。
     * 只判增长（add = 0 ⇒ 等长覆盖/缩短不判）；判定实现只有 quota.c 的一份。
     * 越界 ⇒ `STFS_ERR_QUOTA_EXCEEDED`(-71)：🟦 客观不允许（调用方设的硬上限），
     * **不是** `NO_SPACE`（那种会把"被配额挡"说成"盘满"，调用方会去清理空间）。 */
    if (new_size > old_size) {
        rc = stfs_meta_quota_gate_write(volume, &slot->subject, new_size - old_size);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    rc = file_data_relayout(volume, slot, new_size, old_size, opts->offset, opts->base, len,
                            opts->sparse, ws->fbuf, got, &fh, pbuf, pgot, &dh, &chunk_subj, &at);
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
    /* task-272：把 write_impl 已算出的真实写前/写后尺寸回报给包装尾（不扩 work 帧、不额外读盘、
     *   不改 prepare_data）。内容捷径条目必须记写后真实 attr 尺寸，才能过读侧 P1 尺寸校验。 */
    if (out_old_size != NULL) { *out_old_size = old_size; }
    if (out_new_size != NULL) { *out_new_size = new_size; }
    out->struct_size = (uint32_t)sizeof(*out);
    out->migrated = 0u;                 /* 本批不做迁移（开发包 70 的三档增长归 70） */
    out->bytes_written = len;
    out->deferred_pending = 0u;
    out->new_subject = slot->subject;
    out->affected_count = 0u;           /* 无稳定存储可借用 ⇒ 如实报空，不给出悬垂指针 */
    out->reserved0 = 0u;
    out->affected = NULL;
    /* I7：变更流（提交成功之后；数据类变更按 Windows 形状可无名）。 */
    {
        uint32_t ureason = (new_size > old_size) ? STFS_META_USN_REASON_DATA_EXTEND
                                                 : STFS_META_USN_REASON_DATA_OVERWRITE;
        if (new_size > old_size && opts->offset < old_size) {
            ureason |= STFS_META_USN_REASON_DATA_OVERWRITE;
        }
        stfs_meta_usn_note(ctx, ureason, (uint64_t)slot->subject.a,
                           (slot->has_parent != 0u) ? (uint64_t)slot->parent.a : 0u, NULL, 0u);
    }
    return STFS_OK;
}

/* ==========================================================================
 * ★ W1B Step D · D1a：40 两段式 file_write 实现（prepare_begin/data/commit/abort）
 * ========================================================================== */
typedef struct stfs_meta_file_prep_work {
    uint8_t fbuf[STFS_META_FILE_PAYLOAD_BYTES];
    file_map_stream_t mst;
} stfs_meta_file_prep_work_t;

typedef struct prep_alloc_sink {
    stfs_meta_context_t *ctx;
    stfs_meta_prep_token_t *tok;
} prep_alloc_sink_t;

static int prep_sink_add(void *user, stfs_cluster_t first, uint32_t count)
{
    prep_alloc_sink_t *s = (prep_alloc_sink_t *)user;
    if (s->tok->n_runs >= STFS_META_PREP_MAX_RUNS) { return 0; }
    s->tok->runs[s->tok->n_runs].first = (uint64_t)first;
    s->tok->runs[s->tok->n_runs].count = count;
    s->tok->runs[s->tok->n_runs].reserved = 0u;
    s->tok->n_runs += 1u;
    return 1;
}

static void prep_sink_release_all(void *user)
{
    prep_alloc_sink_t *s = (prep_alloc_sink_t *)user;
    uint32_t i;
    for (i = 0u; i < s->tok->n_runs; i++) {
        uint32_t c = s->tok->runs[i].count;
        if (c == 0u) { continue; }
        (void)stfs_st_unwritten_consume_range(s->ctx->storage_handle,
                                              (stfs_cluster_t)s->tok->runs[i].first, c);
        if (stfs_meta_object_free(s->ctx, (stfs_cluster_t)s->tok->runs[i].first, c) != STFS_OK) {
            stfs_meta_ctx_i(s->ctx)->stats.orphan_clusters += c;
        }
    }
    s->tok->n_runs = 0u;
}

static stfs_status_t prep_resolve_map_blocks(stfs_meta_context_t *ctx,
                                             const stfs_meta_file_head_t *fh, uint32_t old_blocks,
                                             uint32_t b0, uint32_t b1, uint64_t *out_clusters,
                                             file_map_stream_t *st)
{
    uint64_t base = 0u;
    uint32_t has = 0u;
    uint32_t resolved = 0u;
    uint32_t want = b1 - b0 + 1u;
    stfs_cluster_t rf = 0u;
    uint32_t rl = 0u;
    stfs_status_t rc;

    file_map_stream_init(st, ctx, fh->map_blk, (uint64_t)old_blocks);
    for (;;) {
        uint32_t k;
        rc = file_map_stream_next(st, &rf, &rl, &has);
        if (rc != STFS_OK) { return rc; }
        if (has == 0u) { break; }
        if (rl == 0u) { return STFS_ERR_CORRUPT; }
        for (k = b0; k <= b1; k++) {
            if ((uint64_t)k < base || (uint64_t)k >= base + (uint64_t)rl) { continue; }
            if (file_run_is_hole(rf) != 0u) { return STFS_ERR_NOT_SUPPORTED; }
            out_clusters[k - b0] = (uint64_t)(rf + (stfs_cluster_t)((uint64_t)k - base));
            resolved += 1u;
        }
        base += (uint64_t)rl;
    }
    if (base != (uint64_t)old_blocks || resolved != want) { return STFS_ERR_CORRUPT; }
    return STFS_OK;
}

uint32_t stfs_meta_file_write_prep_bytes(uint32_t max_write_len)
{
    if (max_write_len == 0u || max_write_len > (uint32_t)STFS_META_PREP_MAX_BYTES) { return 0u; }
    /* H-262：token 结构 + 尾部批量写 staging（128 KiB），调用方按此分配；驱动上限 262144。 */
    return (uint32_t)(sizeof(stfs_meta_prep_token_t) + STFS_META_PREP_BATCH_BYTES);
}

stfs_status_t stfs_meta_file_write_prep_info(stfs_meta_write_prep_info_t *out)
{
    if (out == NULL) { return STFS_ERR_INVALID_ARG; }
    if (out->struct_size != 0u && out->struct_size < (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->caps = STFS_META_WRITE_PREP_CAP_OVERWRITE | STFS_META_WRITE_PREP_CAP_APPEND |
                STFS_META_WRITE_PREP_CAP_PARTIAL_TAIL;
    out->max_write_len = (uint32_t)STFS_META_PREP_MAX_BYTES;
    out->max_runs = STFS_META_PREP_MAX_RUNS;
    out->token_bytes_hint = (uint32_t)(sizeof(stfs_meta_prep_token_t) + STFS_META_PREP_BATCH_BYTES);
    return STFS_OK;
}

static stfs_status_t prep_fail_begin(stfs_meta_prep_token_t *t, stfs_status_t rc)
{
    if (t != NULL && t->magic == STFS_META_PREP_TOKEN_MAGIC) {
        t->state = STFS_META_PREP_ST_ABORTED;
    }
    return rc;
}

stfs_status_t stfs_meta_file_write_prepare_begin(stfs_handle_t volume,
                                                 const stfs_write_options_t *opts, void *token,
                                                 uint32_t token_bytes,
                                                 stfs_meta_write_prep_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_prep_token_t *t = (stfs_meta_prep_token_t *)token;
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_file_attrs_t at;
    stfs_meta_file_head_t fh;
    stfs_subject_t chunk_subj;
    prep_alloc_sink_t sink;
    file_alloc_sink_t fsink;
    stfs_meta_file_prep_work_t *ws = NULL;
    uint8_t *pbuf;
    uint32_t got = 0u, pgot = 0u, nseg = 0u, rgot = 0u;
    uint32_t mark = 0u;
    uint32_t cap, old_blocks, old_part, nblocks = 0u, b0 = 0u, b1 = 0u;
    uint32_t lused = 0u, fill = 0u, n_after = 0u, tail_replace = 0u;
    uint64_t len, old_size, new_size;
    uint64_t old_tail_cluster = 0u;
    uint32_t kind = 0u;
    uint8_t bhdr[STFS_META_FILE_BLOCKHEAD_BYTES];
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) { return STFS_ERR_INVALID_HANDLE; }
    if (token == NULL) { return STFS_ERR_INVALID_ARG; }
    if (token_bytes < (uint32_t)(sizeof(stfs_meta_prep_token_t) + STFS_META_PREP_BATCH_BYTES)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    memset(t, 0, sizeof(*t));
    t->token_bytes = token_bytes;
    t->magic = STFS_META_PREP_TOKEN_MAGIC;
    t->version = STFS_META_PREP_TOKEN_VERSION;
    t->state = STFS_META_PREP_ST_EMPTY;
    t->volume = volume;
    if (opts != NULL) { t->file_handle = opts->handle; }
    if (out != NULL) {
        if (out->struct_size != 0u && out->struct_size < sizeof(stfs_meta_write_prep_result_t)) {
            return prep_fail_begin(t, STFS_ERR_STRUCT_SIZE_INVALID);
        }
        memset(out, 0, sizeof(*out));
    }
    if (opts == NULL || out == NULL) { return prep_fail_begin(t, STFS_ERR_INVALID_ARG); }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) { return prep_fail_begin(t, rc); }
    if (ctx->tables_present == 0u) { return prep_fail_begin(t, STFS_ERR_RECOVERY_REQUIRED); }
    if (opts->mode != 0u || opts->preallocate_bytes != 0u || opts->sparse != 0u) {
        return prep_fail_begin(t, STFS_ERR_NOT_SUPPORTED);
    }
    if (opts->segments == NULL || opts->segment_count != 1u || opts->segments[0].offset != 0u ||
        opts->base == NULL) {
        return prep_fail_begin(t, STFS_ERR_INVALID_ARG);
    }
    slot = stfs_meta_slot_of(opts->handle, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return prep_fail_begin(t, STFS_ERR_INVALID_HANDLE);
    }
    if (slot->has_parent == 0u) { return prep_fail_begin(t, STFS_ERR_NOT_SUPPORTED); }
    len = opts->segments[0].length;
    rc = stfs_meta_file_lock_check(volume, opts->handle, opts->offset, len, 1u);
    if (rc != STFS_OK) { return prep_fail_begin(t, rc); }
    if (opts->offset > UINT64_MAX - len) { return prep_fail_begin(t, STFS_ERR_INVALID_ARG); }
    if (len == 0u || len > (uint64_t)STFS_META_PREP_MAX_BYTES) {
        return prep_fail_begin(t, STFS_ERR_NOT_SUPPORTED);
    }
    if (stfs_meta_commit_group_pending(volume) != 0u) { return prep_fail_begin(t, STFS_ERR_BUSY); }
    if (stfs_meta_has_snapshots(ctx) != 0u || stfs_meta_refcount_enabled(ctx) != 0u) {
        return prep_fail_begin(t, STFS_ERR_NOT_SUPPORTED);
    }
    if (ctx->obj_scratch == NULL || ctx->obj_scratch_bytes < STFS_META_FILE_PAYLOAD_BYTES) {
        return prep_fail_begin(t, STFS_ERR_NO_SPACE);
    }
    if (ctx->payload_bytes <= STFS_META_FILE_BLOCKHEAD_BYTES ||
        ctx->payload_bytes + STFS_STORAGE_CLUSTER_HEAD_BYTES > STFS_META_PREP_SCRATCH_CLUSTER) {
        return prep_fail_begin(t, STFS_ERR_NOT_SUPPORTED);
    }
    ci = stfs_meta_ctx_i(ctx);
    mark = ci->work_used;
    ws = (stfs_meta_file_prep_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) { return prep_fail_begin(t, STFS_ERR_BUFFER_TOO_SMALL); }
    memset(ws->fbuf, 0, sizeof(ws->fbuf));
    rc = stfs_meta_subject_read_core(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf),
                                     &got, NULL);
    if (rc == STFS_ERR_NOT_FOUND || got == 0u) { rc = STFS_ERR_NOT_SUPPORTED; goto fail; }
    if (rc != STFS_OK) { goto fail; }
    rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
    if (rc != STFS_OK) { goto fail; }
    cap = file_block_cap(ctx);
    if (cap == 0u || fh.block_kind != 1u || file_head_is_v2(&fh) == 0u || fh.first_blk == 0u ||
        fh.block_count == 0u || (fh.flags & (uint32_t)STFS_META_FILE_FLAG_SPARSE) != 0u ||
        (fh.flags & (uint32_t)STFS_META_FILE_FLAG_LARGE) == 0u) {
        rc = STFS_ERR_NOT_SUPPORTED; goto fail;
    }
    pbuf = ctx->obj_scratch;
    rc = file_attr_load(volume, slot, &at, &dv, &dh, pbuf, &pgot, &chunk_subj);
    if (rc != STFS_OK) { goto fail; }
    old_size = at.size_bytes;
    old_blocks = fh.block_count;
    if (old_size == 0u ||
        (uint64_t)old_blocks != (((old_size + (uint64_t)cap - 1ull) / (uint64_t)cap))) {
        rc = STFS_ERR_NOT_SUPPORTED; goto fail;
    }
    new_size = (opts->offset + len > old_size) ? (opts->offset + len) : old_size;
    if (new_size > old_size) {
        rc = stfs_meta_quota_gate_write(volume, &slot->subject, new_size - old_size);
        if (rc != STFS_OK) { goto fail; }
    }
    if (opts->offset == old_size) {
        uint64_t rest;
        kind = STFS_META_PREP_KIND_APPEND;
        old_part = (uint32_t)(old_size % (uint64_t)cap);
        if (old_part != 0u) {
            uint32_t old_used = 0u;
            tail_replace = 1u;
            lused = old_part;
            fill = (len < (uint64_t)(cap - lused)) ? (uint32_t)len : (cap - lused);
            rest = len - (uint64_t)fill;
            n_after = (rest == 0u) ? 0u : (uint32_t)(rest / (uint64_t)cap + ((rest % (uint64_t)cap) != 0u ? 1u : 0u));
            nblocks = 1u + n_after;
            rc = prep_resolve_map_blocks(ctx, &fh, old_blocks, old_blocks - 1u, old_blocks - 1u,
                                         &old_tail_cluster, &ws->mst);
            if (rc != STFS_OK) { goto fail; }
            memset(bhdr, 0, sizeof(bhdr));
            rc = file_block_io(ctx, (stfs_cluster_t)old_tail_cluster, 0u,
                               (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, bhdr, NULL,
                               (uint32_t)STFS_VERIFY_CRC32C);
            if (rc != STFS_OK) { goto fail; }
            rc = file_blockhead_get(bhdr, FILE_BH_V2, NULL, &old_used, NULL);
            if (rc != STFS_OK || old_used != lused) {
                rc = STFS_ERR_NOT_SUPPORTED; goto fail;
            }
        } else {
            lused = cap;
            fill = 0u;
            rest = len;
            n_after = (uint32_t)(rest / (uint64_t)cap + ((rest % (uint64_t)cap) != 0u ? 1u : 0u));
            nblocks = n_after;
            tail_replace = 0u;
        }
    } else if (opts->offset + len <= old_size) {
        kind = STFS_META_PREP_KIND_OVERWRITE;
        b0 = (uint32_t)(opts->offset / (uint64_t)cap);
        b1 = (uint32_t)((opts->offset + len - 1ull) / (uint64_t)cap);
        if (b1 >= old_blocks) { rc = STFS_ERR_NOT_SUPPORTED; goto fail; }
        nblocks = b1 - b0 + 1u;
        rc = prep_resolve_map_blocks(ctx, &fh, old_blocks, b0, b1, t->old_clusters, &ws->mst);
        if (rc != STFS_OK) { goto fail; }
    } else {
        rc = STFS_ERR_NOT_SUPPORTED; goto fail;
    }
    if (nblocks == 0u || nblocks > (uint32_t)STFS_META_PREP_MAX_BLOCKS) {
        rc = STFS_ERR_NOT_SUPPORTED; goto fail;
    }
    t->kind = kind;
    t->flags = 0u;
    t->mount_seq = ctx->mount_seq;
    t->txn_id = (uint64_t)ctx->ledger.txn_id;
    t->cache_epoch = ci->cache_epoch;
    t->generation = slot->generation;
    t->attrs_slot = slot->attrs_slot;
    t->subject = slot->subject;
    t->parent = slot->parent;
    t->chunk_subj = chunk_subj;
    t->old_size = old_size;
    t->new_size = new_size;
    t->write_off = opts->offset;
    t->write_len = len;
    t->old_tail_cluster = old_tail_cluster;
    t->first_blk = (uint64_t)fh.first_blk;
    t->map_blk = (uint64_t)fh.map_blk;
    t->map_version = fh.map_version;
    t->block_count = fh.block_count;
    t->block_kind = fh.block_kind;
    t->fh_flags = fh.flags;
    t->old_blocks = old_blocks;
    t->b0 = b0;
    t->b1 = b1;
    t->cap = cap;
    t->cluster_size = (uint32_t)(ctx->payload_bytes + STFS_STORAGE_CLUSTER_HEAD_BYTES);
    t->payload_bytes = (uint32_t)ctx->payload_bytes;
    t->nblocks = nblocks;
    t->n_runs = 0u;
    t->lused = lused;
    t->fill = fill;
    t->n_after = n_after;
    t->tail_replace = tail_replace;
    memset(&sink, 0, sizeof(sink));
    sink.ctx = ctx;
    sink.tok = t;
    memset(&fsink, 0, sizeof(fsink));
    fsink.add = prep_sink_add;
    fsink.release_all = prep_sink_release_all;
    fsink.user = &sink;
    rc = file_alloc_blocks_sink(ctx, nblocks, &fsink, &nseg, &rgot);
    if (rc != STFS_OK || rgot != nblocks || t->n_runs == 0u) {
        if (rc == STFS_OK) { rc = STFS_ERR_NO_SPACE; }
        goto fail;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->flags = ((kind == STFS_META_PREP_KIND_APPEND) ? STFS_META_WRITE_PREP_FLAG_APPEND
                                                        : STFS_META_WRITE_PREP_FLAG_OVERWRITE) |
                 ((tail_replace != 0u) ? STFS_META_WRITE_PREP_FLAG_TAIL_REPLACE : 0u);
    out->reserved_clusters = nblocks;
    out->runs = t->n_runs;
    out->data_bytes = len;
    t->state = STFS_META_PREP_ST_RESERVED;
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return STFS_OK;
fail:
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return prep_fail_begin(t, rc);
}

stfs_status_t stfs_meta_file_write_prepare_data(stfs_handle_t volume, void *token,
                                                const stfs_write_options_t *opts)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_prep_token_t *t = (stfs_meta_prep_token_t *)token;
    uint8_t *scratch0;
    uint8_t *scratch1;
    uint8_t *stage;
    uint8_t bheads[STFS_META_PREP_BATCH_CLUSTERS * STFS_META_FILE_BLOCKHEAD_BYTES];
    uint32_t stage_bytes, maxb;
    uint32_t i;
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) { return STFS_ERR_INVALID_HANDLE; }
    if (t == NULL || t->magic != STFS_META_PREP_TOKEN_MAGIC ||
        t->version != STFS_META_PREP_TOKEN_VERSION || t->volume != volume) {
        return STFS_ERR_INVALID_ARG;
    }
    if (t->state != STFS_META_PREP_ST_RESERVED) { return STFS_ERR_INVALID_ARG; }
    if (opts == NULL || opts->base == NULL || opts->segments == NULL || opts->segment_count != 1u ||
        opts->segments[0].offset != 0u || opts->segments[0].length != t->write_len ||
        opts->offset != t->write_off || opts->mode != 0u || opts->preallocate_bytes != 0u ||
        opts->sparse != 0u || opts->handle != t->file_handle) {
        return STFS_ERR_INVALID_ARG;
    }
    if (t->nblocks == 0u || t->nblocks > (uint32_t)STFS_META_PREP_MAX_BLOCKS || t->cap == 0u ||
        t->cluster_size == 0u || t->cluster_size > STFS_META_PREP_SCRATCH_CLUSTER) {
        t->state = STFS_META_PREP_ST_FAILED;
        return STFS_ERR_CORRUPT;
    }
    if (t->token_bytes < (uint32_t)sizeof(*t)) {
        t->state = STFS_META_PREP_ST_FAILED;
        return STFS_ERR_CORRUPT;
    }
    scratch0 = t->scratch;
    scratch1 = t->scratch + STFS_META_PREP_SCRATCH_CLUSTER;
    stage = (uint8_t *)(void *)(t + 1);
    stage_bytes = t->token_bytes - (uint32_t)sizeof(*t);
    if (stage_bytes > STFS_META_PREP_BATCH_BYTES) { stage_bytes = STFS_META_PREP_BATCH_BYTES; }
    maxb = stage_bytes / t->cluster_size;
    if (maxb > STFS_META_PREP_BATCH_CLUSTERS) { maxb = STFS_META_PREP_BATCH_CLUSTERS; }
    for (i = 0u; i < t->nblocks; ) {
        stfs_cluster_t cluster = prep_cluster_at(t, i);
        uint8_t bhdr[STFS_META_FILE_BLOCKHEAD_BYTES];
        const uint8_t *data = NULL;
        uint32_t used = 0u;
        stfs_st_io_result_t io;
        if (cluster == (stfs_cluster_t)STFS_CLUSTER_NONE) {
            t->state = STFS_META_PREP_ST_FAILED;
            return STFS_ERR_CORRUPT;
        }
        /* H-262：append 连续满块按簇批写（与 WP=0 append_fast 的 128KiB 批同口径）。
         * 单簇逐写会让 1MiB 变成 258 次 4KiB 设备写（吞吐减半主因）；尾块重建/尾偏块/洞
         * 仍走下面的单簇路径。批写失败退单簇（与 append_fast 批写失败回退同口径）。 */
        if (t->kind == STFS_META_PREP_KIND_APPEND) {
            uint32_t jj0 = (t->tail_replace != 0u) ? (i - 1u) : i;
            uint64_t off0 = (uint64_t)t->fill + (uint64_t)jj0 * (uint64_t)t->cap;
            uint32_t used0 = (t->write_len - off0 > (uint64_t)t->cap)
                                 ? t->cap : (uint32_t)(t->write_len - off0);
            if (!(t->tail_replace != 0u && i == 0u) && used0 == t->cap && maxb >= 2u) {
                uint32_t nbatch = 1u;
                while (nbatch < maxb && i + nbatch < t->nblocks) {
                    stfs_cluster_t c2 = prep_cluster_at(t, i + nbatch);
                    uint32_t jj2 = jj0 + nbatch;
                    uint64_t off2 = (uint64_t)t->fill + (uint64_t)jj2 * (uint64_t)t->cap;
                    uint64_t rem2 = t->write_len - off2;
                    uint32_t u2 = (rem2 > (uint64_t)t->cap) ? t->cap : (uint32_t)rem2;
                    if (c2 != cluster + (stfs_cluster_t)nbatch || u2 != t->cap) { break; }
                    nbatch += 1u;
                }
                if (nbatch >= 2u) {
                    stfs_st_io_result_t bio;
                    uint32_t bi;
                    stfs_status_t brc;

                    for (bi = 0u; bi < nbatch; bi++) {
                        file_blockhead_put(bheads + (size_t)bi * STFS_META_FILE_BLOCKHEAD_BYTES,
                                           FILE_BH_V2, 0u, t->cap,
                                           ((i + bi + 1u) == t->nblocks)
                                               ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                    }
                    memset(&bio, 0, sizeof(bio));
                    bio.struct_size = (uint32_t)sizeof(bio);
                    brc = stfs_st_write_clusters_headed(ctx->storage_handle, cluster, nbatch,
                                                        bheads, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                        opts->base + (size_t)off0, t->cap,
                                                        stage, stage_bytes,
                                                        (uint32_t)STFS_ST_PURPOSE_NORMAL, &bio);
                    if (brc == STFS_OK) {
                        i += nbatch;
                        continue;
                    }
                }
            }
        }
        /* H-266：覆盖写的连续满块同样批写（与 WP=0 overwrite_fast 的 `stfs_st_write_clusters_headed`
         * 批写同口径；旧 prep 覆盖路径逐块单簇写，1MiB 对齐覆盖 = 258 次 4KiB 设备写）。只批
         * 完全落在写区间内、旧块已满、且新簇连续且新旧块号连续的块；首/尾跨边界块仍走下面
         * 的 RMW 单簇路径。批写失败退单簇由下面的单簇路径如实报错。 */
        if (t->kind == STFS_META_PREP_KIND_OVERWRITE && maxb >= 2u) {
            uint64_t wend0 = t->write_off + t->write_len;
            uint64_t bo0 = (uint64_t)(t->b0 + i) * (uint64_t)t->cap;
            if (bo0 < t->old_size && (t->old_size - bo0) >= (uint64_t)t->cap &&
                t->write_off <= bo0 && bo0 + (uint64_t)t->cap <= wend0) {
                uint32_t nbatch = 1u;
                while (nbatch < maxb && i + nbatch < t->nblocks) {
                    uint64_t bo2 = (uint64_t)(t->b0 + i + nbatch) * (uint64_t)t->cap;
                    if (bo2 >= t->old_size || (t->old_size - bo2) < (uint64_t)t->cap) { break; }
                    if (t->write_off > bo2 || bo2 + (uint64_t)t->cap > wend0) { break; }
                    if (prep_cluster_at(t, i + nbatch) != cluster + (stfs_cluster_t)nbatch) { break; }
                    nbatch += 1u;
                }
                if (nbatch >= 2u) {
                    stfs_st_io_result_t bio;
                    uint32_t bi;
                    stfs_status_t brc;

                    for (bi = 0u; bi < nbatch; bi++) {
                        uint32_t kk = t->b0 + i + bi;
                        file_blockhead_put(bheads + (size_t)bi * STFS_META_FILE_BLOCKHEAD_BYTES,
                                           FILE_BH_V2, 0u, t->cap,
                                           ((kk + 1u) == t->old_blocks)
                                               ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                    }
                    memset(&bio, 0, sizeof(bio));
                    bio.struct_size = (uint32_t)sizeof(bio);
                    brc = stfs_st_write_clusters_headed(ctx->storage_handle, cluster, nbatch,
                                                        bheads, (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES,
                                                        opts->base + (size_t)(bo0 - t->write_off), t->cap,
                                                        stage, stage_bytes,
                                                        (uint32_t)STFS_ST_PURPOSE_NORMAL, &bio);
                    if (brc == STFS_OK) { i += nbatch; continue; }
                }
            }
        }
        if (t->kind == STFS_META_PREP_KIND_OVERWRITE) {
            uint32_t k = t->b0 + i;
            uint64_t block_off = (uint64_t)k * (uint64_t)t->cap;
            uint64_t wend = t->write_off + t->write_len;
            uint32_t u = (t->old_size - block_off > (uint64_t)t->cap)
                             ? t->cap : (uint32_t)(t->old_size - block_off);
            if (t->write_off <= block_off && block_off + (uint64_t)u <= wend) {
                data = opts->base + (size_t)(block_off - t->write_off);
            } else {
                stfs_st_io_result_t ro;
                uint32_t old_used = 0u;
                uint64_t start, end;
                memset(&ro, 0, sizeof(ro));
                ro.struct_size = (uint32_t)sizeof(ro);
                rc = stfs_st_cluster_read_ex(ctx->storage_handle,
                                             (stfs_cluster_t)t->old_clusters[i],
                                             scratch0, STFS_META_PREP_SCRATCH_CLUSTER, scratch1,
                                             t->payload_bytes, (uint32_t)STFS_VERIFY_CRC32C, &ro);
                if (rc != STFS_OK) { t->state = STFS_META_PREP_ST_FAILED; return rc; }
                rc = file_blockhead_get(scratch1, FILE_BH_V2, NULL, &old_used, NULL);
                if (rc != STFS_OK || old_used != u) { t->state = STFS_META_PREP_ST_FAILED; return STFS_ERR_CORRUPT; }
                start = (block_off > t->write_off) ? block_off : t->write_off;
                end = ((block_off + (uint64_t)u) < wend) ? (block_off + (uint64_t)u) : wend;
                if (end > start) {
                    memcpy(scratch1 + STFS_META_FILE_BLOCKHEAD_BYTES + (size_t)(start - block_off),
                           opts->base + (size_t)(start - t->write_off), (size_t)(end - start));
                }
                data = scratch1 + STFS_META_FILE_BLOCKHEAD_BYTES;
            }
            used = u;
            file_blockhead_put(bhdr, FILE_BH_V2, 0u, used,
                               ((k + 1u) == t->old_blocks) ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
        } else {
            if (t->tail_replace != 0u && i == 0u) {
                stfs_st_io_result_t ro;
                uint32_t old_used = 0u;
                memset(&ro, 0, sizeof(ro));
                ro.struct_size = (uint32_t)sizeof(ro);
                rc = stfs_st_cluster_read_ex(ctx->storage_handle,
                                             (stfs_cluster_t)t->old_tail_cluster,
                                             scratch0, STFS_META_PREP_SCRATCH_CLUSTER, scratch1,
                                             t->payload_bytes, (uint32_t)STFS_VERIFY_CRC32C, &ro);
                if (rc != STFS_OK) { t->state = STFS_META_PREP_ST_FAILED; return rc; }
                rc = file_blockhead_get(scratch1, FILE_BH_V2, NULL, &old_used, NULL);
                if (rc != STFS_OK || old_used != t->lused) { t->state = STFS_META_PREP_ST_FAILED; return STFS_ERR_CORRUPT; }
                memcpy(scratch1 + STFS_META_FILE_BLOCKHEAD_BYTES + t->lused, opts->base, (size_t)t->fill);
                used = t->lused + t->fill;
                file_blockhead_put(bhdr, FILE_BH_V2, 0u, used,
                                   (t->n_after == 0u) ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                data = scratch1 + STFS_META_FILE_BLOCKHEAD_BYTES;
            } else {
                uint32_t jj = (t->tail_replace != 0u) ? (i - 1u) : i;
                uint64_t off_in_write = (uint64_t)t->fill + (uint64_t)jj * (uint64_t)t->cap;
                used = (t->write_len - off_in_write > (uint64_t)t->cap)
                           ? t->cap : (uint32_t)(t->write_len - off_in_write);
                file_blockhead_put(bhdr, FILE_BH_V2, 0u, used,
                                   ((i + 1u) == t->nblocks) ? (uint32_t)STFS_META_FILE_BLOCK_FLAG_LAST : 0u);
                data = opts->base + (size_t)off_in_write;
            }
        }
        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        rc = stfs_st_cluster_write_headed_ex(ctx->storage_handle, cluster, scratch0,
                                             STFS_META_PREP_SCRATCH_CLUSTER, bhdr,
                                             (uint32_t)STFS_META_FILE_BLOCKHEAD_BYTES, data, used,
                                             (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                             STFS_ST_REENT_HEADED_FRESH, &io);
        if (rc != STFS_OK) { t->state = STFS_META_PREP_ST_FAILED; return rc; }
        i += 1u;
    }
    /* P1-1：记录本次 prep 写覆盖的连续 4K 对齐页（最多前 8 页）快照，供 commit 尾做内容捷径学习。
     *   未对齐/不足 4K 的写无完整页 ⇒ note_valid=0（与 legacy file_content_note_write 同口径，保守 miss）。 */
    t->note_valid = 0u;
    t->note_len = 0u;
    t->note_off = 0u;
    {
        uint64_t wend = t->write_off + t->write_len;
        uint64_t b0 = (t->write_off + 4095ull) >> 12;
        uint64_t b1 = wend >> 12;
        if (b1 > b0) {
            uint64_t np = b1 - b0;
            uint64_t noff = b0 << 12;
            if (np > (uint64_t)STFS_META_PREP_NOTE_PAGES) { np = (uint64_t)STFS_META_PREP_NOTE_PAGES; }
            if (noff >= t->write_off && (noff - t->write_off) + (np << 12) <= t->write_len) {
                t->note_off = noff;
                t->note_len = (uint32_t)(np << 12);
                memcpy(t->note_data, opts->base + (size_t)(noff - t->write_off), (size_t)t->note_len);
                t->note_valid = 1u;
            }
        }
    }
    t->state = STFS_META_PREP_ST_DATA_READY;
    return STFS_OK;
}

stfs_status_t stfs_meta_file_write_commit(stfs_handle_t volume, void *token,
                                          stfs_write_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_prep_token_t *t = (stfs_meta_prep_token_t *)token;
    stfs_meta_file_prep_t prep;
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_file_attrs_t at;
    stfs_meta_file_head_t fh;
    stfs_subject_t chunk_subj;
    stfs_meta_file_prep_work_t *ws = NULL;
    file_rd_meta_t *wrdc = NULL;
    uint8_t *pbuf;
    uint32_t got = 0u, pgot = 0u, applied = 0u, mark = 0u;
    stfs_status_t rc;
    uint32_t from;
    stfs_pred_decision_t pred_dec;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) { return STFS_ERR_INVALID_HANDLE; }
    if (t == NULL || t->magic != STFS_META_PREP_TOKEN_MAGIC ||
        t->version != STFS_META_PREP_TOKEN_VERSION || t->volume != volume) {
        return STFS_ERR_INVALID_ARG;
    }
    if (t->state != STFS_META_PREP_ST_DATA_READY) { return STFS_ERR_INVALID_ARG; }
    if (out == NULL) { return STFS_ERR_INVALID_ARG; }
    ci = stfs_meta_ctx_i(ctx);
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) { return rc; }
    if (ctx->tables_present == 0u) { return STFS_ERR_RECOVERY_REQUIRED; }
    /* D5：只与本文件的可见事实比对（全局 txn_id/cache_epoch 会因其它文件提交而前进，
     * 不能拿来否掉同一波并发 prepare 的 commit；本文件被改动必体现在 fh/at/slot 上）。 */
    if (ctx->mount_seq != t->mount_seq) {
        return STFS_ERR_BUSY;
    }
    slot = stfs_meta_slot_of(t->file_handle, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE || slot->has_parent == 0u ||
        slot->generation != t->generation || slot->attrs_slot != t->attrs_slot ||
        !file_rd_subject_eq(&slot->subject, &t->subject) ||
        !file_rd_subject_eq(&slot->parent, &t->parent)) {
        return STFS_ERR_BUSY;
    }
    if (ctx->obj_scratch == NULL || ctx->obj_scratch_bytes < STFS_META_FILE_PAYLOAD_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    mark = ci->work_used;
    ws = (stfs_meta_file_prep_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) { return STFS_ERR_BUFFER_TOO_SMALL; }
    memset(ws->fbuf, 0, sizeof(ws->fbuf));
    rc = stfs_meta_subject_read_core(volume, &slot->subject, ws->fbuf, (uint32_t)sizeof(ws->fbuf),
                                     &got, NULL);
    if (rc == STFS_ERR_NOT_FOUND || got == 0u) { rc = STFS_ERR_BUSY; goto restore_busy; }
    if (rc != STFS_OK) { goto fail_abort; }
    rc = stfs_meta_filehead_validate(ws->fbuf, got, &fh);
    if (rc != STFS_OK) { rc = STFS_ERR_BUSY; goto restore_busy; }
    if (fh.block_kind != t->block_kind || fh.flags != t->fh_flags ||
        (uint64_t)fh.first_blk != t->first_blk || fh.block_count != t->block_count ||
        fh.map_version != t->map_version || (uint64_t)fh.map_blk != t->map_blk) {
        rc = STFS_ERR_BUSY; goto restore_busy;
    }
    pbuf = ctx->obj_scratch;
    rc = file_attr_load(volume, slot, &at, &dv, &dh, pbuf, &pgot, &chunk_subj);
    if (rc == STFS_ERR_NOT_FOUND) { rc = STFS_ERR_BUSY; goto restore_busy; }
    if (rc != STFS_OK) { goto fail_abort; }
    if (at.size_bytes != t->old_size || (uint64_t)at.file_id != t->subject.a) {
        rc = STFS_ERR_BUSY; goto restore_busy;
    }
    wrdc = file_rd_cache_get(ctx, slot);
    if (wrdc != NULL) {
        wrdc->valid = 0u;
        wrdc->rd_valid = 0u;
        wrdc->dbuf_valid = 0u;
        wrdc->dbuf_patch_valid = 0u;
        memset(&wrdc->at, 0, sizeof(wrdc->at));
        memset(&wrdc->fh, 0, sizeof(wrdc->fh));
    }
    memset(&prep, 0, sizeof(prep));
    prep.tok = t;
    if (t->kind == STFS_META_PREP_KIND_APPEND) {
        rc = file_append_fast(volume, slot, t->new_size, t->old_size, t->write_off, NULL,
                              t->write_len, &fh, pbuf, pgot, &dh, &chunk_subj, &at,
                              (uint32_t)FILE_HOLE_NONE, &applied, &prep);
    } else if (t->kind == STFS_META_PREP_KIND_OVERWRITE) {
        rc = file_overwrite_fast(volume, slot, t->new_size, t->old_size, t->write_off, NULL,
                                 t->write_len, ws->fbuf, got, &fh, pbuf, pgot, &dh, &chunk_subj,
                                 &at, (uint32_t)FILE_HOLE_NONE, &applied, &prep);
    } else {
        rc = STFS_ERR_NOT_SUPPORTED;
    }
    if (rc == STFS_OK && applied != 0u) {
        prep_consume_unwritten(ctx, t);
        t->state = STFS_META_PREP_ST_COMMITTED;
        out->struct_size = (uint32_t)sizeof(*out);
        out->migrated = 0u;
        out->bytes_written = t->write_len;
        out->deferred_pending = 0u;
        out->new_subject = slot->subject;
        out->affected_count = 0u;
        out->reserved0 = 0u;
        out->affected = NULL;
        {
            uint32_t ureason = (t->new_size > t->old_size) ? STFS_META_USN_REASON_DATA_EXTEND
                                                           : STFS_META_USN_REASON_DATA_OVERWRITE;
            if (t->new_size > t->old_size && t->write_off < t->old_size) {
                ureason |= STFS_META_USN_REASON_DATA_OVERWRITE;
            }
            stfs_meta_usn_note(ctx, ureason, (uint64_t)slot->subject.a,
                               (slot->has_parent != 0u) ? (uint64_t)slot->parent.a : 0u,
                               NULL, 0u);
        }
        if (t->write_len > 0u) {
            uint64_t np = ((t->write_off + t->write_len - 1ull) >> 12) - (t->write_off >> 12) + 1ull;
            if (np > 0xFFFFFFFFull) { np = 0xFFFFFFFFull; }
            (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, (uint32_t)np);
            /* P1-1：prep 提交成功分支补写侧预测钩子（与 legacy 写尾同口径）——先记录写流访问事件，
             *   再走统一写尾（WrPred/内容捷径/app 写事件）；数据来自 prepare_data 存的 token 快照。 */
            {
                uint32_t plen = (t->write_len > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)t->write_len;
                if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_STREAM) != 0) {
                    stfs_pred_on_access(ctx, slot, 1u, t->write_off, plen, t->new_size, &pred_dec);
                }
                file_pred_write_tail(ctx, slot, t->write_off, plen, t->old_size, t->new_size,
                                     (t->note_valid != 0u && t->note_len != 0u) ? t->note_data : NULL,
                                     t->note_off, t->note_len);
            }
        }
        stfs_meta_ctx_i(ctx)->work_used = mark;
        return STFS_OK;
    }
    from = prep.released_upto;
    prep_release_runs(ctx, t, from);
    t->state = STFS_META_PREP_ST_ABORTED;
    stfs_meta_ctx_i(ctx)->work_used = mark;
    if (rc == STFS_OK) { rc = STFS_ERR_NOT_SUPPORTED; }
    return rc;
restore_busy:
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return rc;
fail_abort:
    prep_release_runs(ctx, t, 0u);
    t->state = STFS_META_PREP_ST_ABORTED;
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return rc;
}

void stfs_meta_file_write_abort(stfs_handle_t volume, void *token)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_prep_token_t *t = (stfs_meta_prep_token_t *)token;
    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) { return; }
    if (t == NULL || t->magic != STFS_META_PREP_TOKEN_MAGIC ||
        t->version != STFS_META_PREP_TOKEN_VERSION || t->volume != volume) {
        return;
    }
    if (t->state != STFS_META_PREP_ST_RESERVED && t->state != STFS_META_PREP_ST_DATA_READY &&
        t->state != STFS_META_PREP_ST_FAILED) {
        return;
    }
    prep_release_runs(ctx, t, 0u);
    t->state = STFS_META_PREP_ST_ABORTED;
}
/* Conservative capacity proof: the internal file call graph is acyclic; each of
 * these 15 frame types occurs at most once on a stack. Count ALL frames, not
 * only today's longest path, plus worst-case caller-base alignment padding.
 * External callbacks must not re-enter the same context (see meta.h INV-2).
 * x86_64 sum: 100608 B; longest audited path: write/truncate -> after_evict ->
 * dissolve -> relayout -> overwrite_fast -> shard_read (52992 B).
 * Keep this list in sync with every stfs_meta_work_acquire site above. */
#define FILE_WORK_FRAME(t) ((sizeof(t) + 7u) & ~(size_t)7u)
STFS_STATIC_ASSERT(
    FILE_WORK_FRAME(file_chain_write_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_seek_work_t) +
    FILE_WORK_FRAME(file_map_shard_read_work_t) +
    FILE_WORK_FRAME(file_map_load_work_t) +
    FILE_WORK_FRAME(file_pack_fill_member_work_t) +
    FILE_WORK_FRAME(stfs_meta_pack_absorb_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_ioctl_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_read_work_t) +
    FILE_WORK_FRAME(file_append_fast_work_t) +
    FILE_WORK_FRAME(file_overwrite_fast_work_t) +
    FILE_WORK_FRAME(file_data_relayout_work_t) +
    FILE_WORK_FRAME(file_pack_dissolve_member_work_t) +
    FILE_WORK_FRAME(file_pack_after_evict_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_truncate_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_write_work_t) +
    FILE_WORK_FRAME(stfs_meta_file_prep_work_t) +
    7u <= STFS_META_WORK_BYTES,
    "work arena must fit every file frame plus alignment padding");
STFS_STATIC_ASSERT((STFS_META_WORK_BYTES & 7u) == 0u, "work arena size alignment");
#undef FILE_WORK_FRAME
