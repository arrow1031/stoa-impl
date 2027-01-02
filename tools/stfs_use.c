/*
 * stfs_use.c — 宿主侧「**设备承载模式**」使用工具（L1.5：在真实介质的**偏移**上做文件级操作）
 * ============================================================================
 * 归属：`stoa-impl/tools/`（**共享工程工具**；不是任何开发包动作的交付面）。
 *
 * 它补的缺口（就绪判断 L1 之上的一层）：
 *   `stfs_image` 只能把**整个常规文件**当成卷（偏移 0），而真盘上 StFS 卷躺在
 *   **分区**里（起始 `start_lba=2048`）。本工具让同一条 20/30/40 链路在
 *   「**介质 + 起始 LBA**」上成立，于是"真盘上真实使用这个文件系统"第一次有了入口。
 *
 * 介质抽象**一律复用现成的**（本文件不新写第二套物理访问，也不新写偏移换算）：
 *   · 常规文件介质：包 20 `stfs_sp_user_open()`（既有）；
 *   · 物理盘介质  ：`tools/stfs_physdisk.{h,c}`——只读核身 + 显式盘号 + 序列号硬闸
 *                   + 宿主 boot/system 拒绝 + 两阶段打开（`stfs_phys_identify()` → `stfs_phys_open()`）；
 *   · **卷在介质内的偏移**：包 20 `stfs_sp_offset_attach()`（既有，S2 加性扩展）——
 *     它把"LBA 0 = 卷起点"叠在底层设备之上，并对齐/越界做明确拒绝。
 *     ⇒ 本工具**零偏移算术**：`start_lba` 只交给 `stfs_placement` 与包 20。
 *
 * 子命令（`<medium>` = `--image <path>` 或 `--disk N --expect-serial SN`）：
 *   probe                      只读核身（零写）：物理盘身份+护栏，或卷只读挂载+总账核验
 *   ledger                     只读：总账核验 + 卷信息（零写）
 *   mkdir   <path>             建目录
 *   create  <path>             建空文件
 *   put     <path> <hostfile>  建文件并把宿主文件内容写入（>1992 B ⇒ 独立簇块链；B8 起文件头 40 B）
 *   putpat  <path> <bytes> [--seed S]   写入确定性非零模式（便于比对）
 *   get     <path> [--seed S] [--out F] 读回并**逐字节 + CRC32C** 比对（见下"读回"）
 *   ls      [path]             列目录
 *   stat    <path>             属性
 *   rm      <path>             删除（文件或目录；目录用 --recursive）
 *   putfile <path> <hostfile> [--offset O] [--len N]   **流式**写入（内存有界，任意大小）
 *   getfile <path> <hostfile> [--offset O] [--len N]   **流式**读回（内存有界，任意大小；
 *                               --len 越过 EOF 时夹到 EOF，并在摘要里写 clamped=1 (req/actual)）
 *   extents <path>             **只读**：物理连续段数 `runs` / 链长 `block_count`
 *   truncate <path> <bytes>    截断（缩/扩同一路径；扩的部分补 0）
 *   rescue [--regions N] [--repair] [--payload]
 *                              **只读**：50 抢救勘察入口（坏点跳过＋点名、元数据优先、账目守恒）
 *   footprint [--reset] [--file <id>]   **不碰介质**：70 脚印内存面遥测（纯内存）
 *   media-bulk <mib> --at-lba L    **介质级**（非文件级）多 MiB 写入→读回→CRC 比对
 *
 * ---- 读回（`get`）：**两条独立路径**互相印证 ------------------------------------
 * 数据块链落地后（包 40 `file_data_relayout`，审计 §5.14.1 第 2 条）：
 *   ① **公开面** `stfs_meta_file_read()`：把返回码与 `bytes_read` 打印出来（它过去对
 *      `size != 0` 一律 `NOT_SUPPORTED`，现在应返回 `OK`）；
 *   ② **盘上布局独立读回**（不借用 40 的读路径）：载荷内布局直接取数据区；独立簇块链
 *      按 `next_blk` 逐块跟随（经包 30 的字节范围读，自带簇头 CRC32C），并独立校验
 *      `block_count` / `used` / 末块标志 / 链总长。
 * 两条路径都必须与期望模式**逐字节 + CRC32C** 一致，且互相逐字节一致；
 * `--out` 落盘的是 ① 的内容，便于宿主侧独立 `sha256` 比对。
 *
 * ---- 分配器（必须知道的事实）--------------------------------------------------
 * 40 的簇分配来自宿主回调（`host.alloc_clusters`）。本工具沿用 `stfs_image` 的做法：
 * 先**只读挂载**一次，从总账与主体表算出**水印**（保留区 + 元数据表 + 全部在用对象），
 * 再以该水印为分配起点做读写挂载。否则从簇 1 起会把总账自述的 `checkpoint/root_log/
 * crossfile` 区间与上一次会话的对象**整片覆盖**。
 *
 * 分配策略是**位图 + 连续优先 + next-fit**（不是单调 bump），且 `free` **真的回收**：
 *   · 必须回收的理由：数据块链落地后，每次 `file_write` 都触发 40 的**整链重新布局**
 *     （`file_data_relayout`：读旧内容 + 覆盖写 → 新链 → 提交后释放旧链）。若 `free`
 *     是空操作，流式写 66 MB 会被逐块放大约 5 倍 ⇒ 小卷必然 `NO_SPACE`。
 *   · 连续性：`alloc_clusters(count)` 一次返回**连续** count 簇（40 的宿主契约），
 *     起搜点单调前推 ⇒ 顺序写的段数尽量少；到头才回绕复用空洞。
 *   · 安全：位图初值 = 水印，`[0, wm)` 一律标"已用"（上次会话泄漏的簇宁可浪费不误发）；
 *     本会话内 40 释放的簇一定是它自己申请过的 ⇒ 清位准确。
 * 本工具**不持久化**位图（包 70 的位图尚未接线），故每次运行都要靠那次只读扫描重建。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "safepath.h"
#include "storage.h"
#include "stfs_storage_layout.h"
#include "stfs_disk_layout.h"
#include "meta.h"
#include "stfs_meta_layout.h"
#include "journal.h"          /* T15：50 日志体系（检查点/恢复）触发面 */
#include "stfs_block_alloc.h" /* 批 70-F：包 70 的**有状态空闲空间分配器**（唯一权威） */
#include "stfs_physdisk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#if defined(_WIN32)
#  include <windows.h>      /* B5/L1：QueryPerformanceCounter 做单调时钟（仅延迟基线用） */
#endif

/* ---------------------------------------------------------------- 常量 */

/* ★伪装坏簇块注入的专用错误码（测试设施；30/70 接线时按同值 -140 纳入公共枚举）。 */
#ifndef STFS_ERR_IO_BAD
#define STFS_ERR_IO_BAD       (-140)
#endif

#define USE_SECTOR            512u
#define USE_DEFAULT_CLUSTER   4096u
#define USE_BMP_SLOTS         8u
/* 包 70 分配器的上下文存储：不透明类型，大小由 `stfs_blk_alloc_ctx_bytes()` 给出。
 * 这里按 8 字节对齐给足（初始化时**校验**够不够，不够就如实失败，不硬塞）。 */
#define USE_ALLOC_CTX_WORDS   64u
#define USE_SLOT_CAP          64u

/* ★坏簇全卷扫描默认关闭：15M 簇要 ~48 s，而挂载机制上限是秒级（用户：慢比卡顿更可怕）。 */
static int g_deep_scan = 0;
/* 40 包的映射段数诊断出口（见 file.c；freestanding，不在包内打印）。 */
extern const char *stfs_debug_site;
extern unsigned stfs_debug_append_mn;
extern unsigned stfs_debug_append_nnew;
extern unsigned stfs_debug_append_nseg;
extern unsigned stfs_debug_append_nn;
extern unsigned stfs_debug_append_applied;
extern unsigned stfs_debug_rd_cluster_calls;
extern unsigned stfs_debug_rd_cluster_bytes;
extern unsigned stfs_debug_rd_range_calls;
extern unsigned stfs_debug_rd_range_bytes;
extern unsigned stfs_debug_rd_init_calls;
extern unsigned stfs_debug_rd_init_bytes;
extern int stfs_debug_force_arena;
extern unsigned stfs_debug_mapseg_n;
extern unsigned stfs_debug_mapseg_branch;

static double use_now_s(void)
{
#if defined(_WIN32)
    return (double)GetTickCount64() / 1000.0;
#else
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}
#define USE_ENUM_MAX          128u
/*
 * 枚举**页数**上限（本工具自己的防死循环护栏，不是实现的容量上限）。
 *
 * 为什么从 64 提到 4096：包 40 的目录是**块链**，且实现按"块边界 = 页边界"返回
 * （见 `stfs_meta_dir_enum` 的函数头注释：条目名是借用指针，只在"本调用只读一块"时有效）。
 * 于是"一页最多返回**一个块**的条目"（当前每块 4 条）⇒ 每页至多 4 条。
 * 64 页只能看到 256 条，会把"第 257 条起"当成不存在（**少看 = 错报**）。
 * 4096 页 × 4 条/页 ≈ 16 384 条/目录，足以覆盖本工具的证据场景。
 */
#define USE_ENUM_PAGES        4096u
/* 文件载荷上限（= 40 的 `STFS_META_FILE_PAYLOAD_BYTES`）；数据区起点 = 头 + 块头。 */
#define USE_FILE_DATA_OFF     (STFS_META_FILEHEAD_BYTES + STFS_META_FILE_BLOCKHEAD_BYTES)
#define USE_FILE_DATA_MAX     (STFS_META_FILE_PAYLOAD_BYTES - USE_FILE_DATA_OFF)
/*
 * 单文件数据上限（**本工具的宿主缓冲上限**，不是实现的极限）。
 *
 * 历史：这里曾是 2000 B，因为包 40 只把数据放对象载荷内（超限 ⇒ `NOT_SUPPORTED`）。
 * 数据块链落地后（包 40 `file_data_relayout`，审计 §5.14.1 第 2 条），**超过内联上限会
 * 改走独立簇块链**，单文件上限改由"卷剩余空间"决定；本工具只需一个宿主缓冲上限。
 * **B8（2026-10-07）**：文件头 32 B → 40 B（地址域 u64）⇒ 内联上限 2000 B → **1992 B**
 * （= 载荷 2048 − 40 头 − 16 块头）。边界已实测钉住：1992 B ⇒ 内联单块，1993 B ⇒ 块链
 * （`tools/README.md` D7'、`tools/use_e2e.py` §5）。
 */
/* 单次文件写/读的搬运上限。
 * 2026-09-29 真盘实测修正：原 8 MiB ⇒ 66 MB 要 9 次调用，而 40 层**每次 file_write 都整链重布局**
 * （file.c 的 file_chain_write）⇒ 总代价 O(n^2)：@0=8s、@8M=18.6s、@16M/@24M 超 20s（看起来像卡死）。
 * 提高到 128 MiB 后 66 MB 一次搬完 ⇒ **只重布局一次** ⇒ 恢复线性。
 * 这是"大文件直接拿大的做"的落地（人类 2026-09-29 指示）。 */
/*
 * 单次文件读/写的搬运上限。**这是默认值，不是锁** ✗（R3：可变形的量应当是"可定行为 + 默认值" ✓）：
 * 每命令可用 `--chunk-bytes N` 覆盖（下一步接 CLI ✓）；生效值必须打印（透明 ✓）。
 * 8 MiB 是**已验证**的默认；128 MiB 那笔是未证实的实验，已退回（该压的压 ✓）。
 */
#define USE_FILE_MAX_BYTES    (8u * 1024u * 1024u)
/* 模式标记：16 B 唯一前缀，供"介质级"扫描定位（也便于人眼确认非零数据）。 */
#define USE_PAT_MAGIC_LEN     16u
/* 恰 16 字节、**不带 NUL**（故逐字符初始化：字符串字面量会多出一个结尾 NUL）。 */
static const char USE_PAT_MAGIC[USE_PAT_MAGIC_LEN] = {
    'N', 'X', 'F', 'S', 'U', '1', 'P', 'A', 'T', 'T', 'E', 'R', 'N', '!', '!', '!'
};

/* ---------------------------------------------------------------- 宿主回调 */

/*
 * 簇分配器：**包 70 的"有状态空闲空间分配器"**（批 70-F）。
 *
 * 权属变化（设计总纲 L1070-1073 + `决策-有状态分配器.md` R1）：本文件此前有一段
 * **位图替身**（自己维护 1 bit/簇、自己找连续段、自己不落盘）—— 那正是"第二套空闲权威"。
 * 批 70-F 起替身**同批移除**：工具只经包 70 的公开面工作，宿主回调五件套逐项映射：
 *   · `alloc_clusters(count, purpose)` → `stfs_blk_alloc_reserve`（purpose 原样透传：
 *     0 = 常规 / 1 = 紧急，与 30 层 `STFS_ST_PURPOSE_*` 同值）；
 *   · `free_clusters`                 → `stfs_blk_alloc_release`（只认**本会话发出过**的区间）；
 *   · `query_states`                  → `stfs_blk_alloc_states`（0/2 同值；保留区报"已用"）；
 *   · `space_used`                    → `stfs_blk_alloc_space`（簇数 × 簇大小；只用于状态回报）；
 *   · `now_ns`                        → 与分配器无关（原样保留）。
 * 为什么仍然严格满足 40 的宿主契约（`meta.h` 的 `stfs_meta_host_fns_t`）：包 70 的
 * `reserve` 就是"连续 count 个簇 + next-fit（顺序写 ⇒ 段数尽量少）+ 到头回绕复用空洞"
 * 的同一口径，且 `release` 是**真的**归还（写一个 66 MB 文件时 40 会 `file_data_relayout`：
 * 复制旧内容 + 新链 + 提交后释放旧链；若 `free_clusters` 是空操作就会只增不减 ⇒ NO_SPACE）。
 *
 * 安全性（R1/R2/R5）：状态**不落盘**（零格式改动、零迁移成本）；每次进程内按盘上真相
 * **重建**一次 —— **逐区间精确记账**（活①：旧的 `[0, wm)` 一刀切会永久搁死上一次会话
 * 释放过的簇 ⇒ 水位单调上涨、反复覆写即 NO_SPACE）：保留区 + 元数据表 + 快照/子卷根对象
 * + 主体表逐行 obj/dst + 主体分片 + `FILE` 行经公开映射面展开的数据段，全部记成"已用"；
 * 记账不下的活跃对象**拒绝挂载**（绝不猜成空闲）。`seal` 时按 30 层的**逐簇**坏道判据
 * 先验否决（R2：判据"查不到"时**不得当"好"**，要么拒、要么显式授权降级且可见）。
 */
typedef struct {
    uint64_t  nclusters;       /* 簇总数（由 30 的几何推出，见 vol_bind） */
    uint64_t  busy_fail;       /* 连续申请失败次数（诊断：主机侧观察到的 NO_SPACE） */
    uint64_t  wm;              /* 本次重建用的水印（打印/诊断） */
    uint64_t  free_via_hold;   /* 经"授权通道"（hold→unhold）标回空闲的簇数（可见留痕） */
    uint64_t  free_reject;     /* `free_clusters` 被拒次数（不静默：真拒了就记账） */
    uint64_t  last_alloc_ns;   /* B2 6-α：上一次成功发簇的时间戳（冷却闸门"空置时长"的**实测**源） */
    uint8_t  *scratch;         /* 包 70 的状态码表内存（每簇 2 bit；由本工具 malloc） */
    uint32_t  scratch_bytes;   /* = STFS_BLK_ALLOC_SCRATCH_BYTES(nclusters) */
    uint32_t  ready;           /* 1 = 已 init + 精确记账 + seal（可以发簇） */
    uint32_t  bad_unavailable; /* 1 = 30 层坏道判据不可用 ⇒ 已显式授权降级（可见、留痕） */
    uint32_t  reserved0;
    uint64_t  ctx_words[USE_ALLOC_CTX_WORDS];   /* 包 70 上下文（8 字节对齐） */
} use_alloc_t;

#define USE_ALLOC_CTX(v) ((stfs_blk_alloc_ctx_t *)(void *)(v)->alloc.ctx_words)

/* 位图替身（`use_bit_get/set`、`use_find_run*`、`use_alloc_clusters`、`use_free_clusters`、
 * `use_alloc_seed_watermark`、`use_query_states`）已在批 70-F **同批移除**：空闲空间权威
 * 归包 70。本文件的回调实现见下方（`use_query_states` 等，位于 `use_vol_t` 之后——
 * 它们需要卷上下文才能问到 30 层的坏道判据）。 */

static int64_t use_now_ns(void *cookie)
{
    (void)cookie;
    static int64_t use_now_ns_last = 0;
    int64_t t = (int64_t)time(NULL) * INT64_C(1000000000);
    if (t <= use_now_ns_last) { t = use_now_ns_last + INT64_C(1000000); }
    use_now_ns_last = t;
    return t;
}

/* ---------------------------------------------------------------- 承载上下文 */

typedef enum { CARRIER_NONE = 0, CARRIER_IMAGE = 1, CARRIER_PHYS = 2 } carrier_kind_t;

typedef struct {
    carrier_kind_t kind;
    const char    *image_path;
    uint32_t       disk_no;
    const char    *expect_serial;
    uint32_t       allow_stfs_part;
    uint32_t       range_only;         /* --range-only: 范围式护栏（装进已有分区/未分配段） */      /* --allow-stfs-partition：判据⑥ opt-in 放宽（默认 0） */
    uint32_t       io_timeout_ms;     /* --io-timeout-ms：0 = 用 STFS_SAFEPATH_IO_TIMEOUT_MS（AC-20.2 默认）*/
    uint64_t       start_lba;
    uint32_t       start_lba_given;   /* ★#24-B1：1 = 命令行**出现过** --start-lba。
                                       *   判"给没给"只能看参数是否出现，不能看值：
                                       *   0 是合法值（卷在介质起点，演练常态）。 */
    uint64_t       count_sectors_decl;   /* --count-sectors：分区长度（0 只在 count_sectors_auto=1 时成立） */
    uint32_t       count_sectors_auto;   /* ★#24-B1：1 = 用户显式写了字面量 `auto`。
                                       *   旧版用**数值 0** 表达"自动"，而 0 扇区不是合法分区长度
                                       *   ⇒ 打错 / 脚本变量为空会静默退化成"整个介质"，
                                       *   正是帮助里警告的"簇空间伸到分区之外"（真盘 = 写别的分区）。 */
    uint32_t       device_block_size;
    uint32_t       cluster_size;

    /* —— B5 真机：三件套 + 坏道区间（**全部在打开写句柄之前**校验/装配）—— */
    const char    *expect_model;      /* --expect-model：逐字节比对的型号（realdisk 场景必填） */
    uint64_t       expect_bytes;      /* --expect-bytes：形状判据的容量期望（0 = 本场景不检查） */
    uint32_t       expect_bytes_given;/* ★1 = 用户显式给了 --expect-bytes（硬比对）；0 = 自动（用设备自报 + 交叉校验） */
    uint32_t       expect_sector;     /* --expect-sector-size：形状判据的逻辑扇区（0 = 不检查） */
    uint32_t       erase_ack;         /* --i-know-this-erases-the-disk（双确认的后一半） */
    uint32_t       readonly_cmd;      /* ★1 = 只读命令：不要求破坏性双确认（身份闸照旧） */
    const char    *selftest_identity; /* --selftest-identity：离线自测的**注入身份**（不碰真设备） */
    const char    *scenario;          /* --scenario realdisk[-l1|-l2|-l3|-l4] */
    uint64_t       bad_lba;           /* --bad-lba：坏道区间起始 LBA（512 B 单位） */
    uint64_t       bad_count;         /* --bad-count：坏道区间扇区数（0 = 不启用） */
    uint64_t       bad_c0, bad_c1;    /* 由 bad_lba/bad_count 换算出的**卷内簇区间** [c0,c1) */
    uint32_t       bad_carve;         /* 1 = 把区间从可用簇集里挖掉（默认）；0 = L2 负对照 */
    uint64_t       bad_io_hits;       /* 落入坏道区间的**设备读写次数**（实现缺陷的度量） */
    uint64_t       bad_io_expected;   /* L2 负对照**有意**打进去的次数（允许值） */
    stfs_sp_device_t mdev_raw;        /* 未包装的介质设备（守卫包装器转调它） */
    uint32_t       mdev_wrapped;
    uint32_t       exit_code;         /* 介质/护栏失败的**规定退出码**（0 = 用默认 1） */

    /* —— 介质（整盘/整文件视角）—— */
    stfs_sp_user_ctx_t    uctx;      /* 镜像：包 20 的用户态上下文 */
    stfs_phys_identity_t  ident;     /* 物理盘：核身结果 */
    stfs_sp_device_t      mdev;      /* 介质设备（LBA 0 = 介质起点） */
    stfs_handle_t         mhandle;
    int                   mopen;

    /* —— 卷视图（偏移包装；start_lba == 0 时直接复用介质设备）—— */
    stfs_sp_offset_ctx_t  octx;
    stfs_sp_device_t      vdev;
    stfs_handle_t         vhandle;
    int                   wrapped;
    uint64_t              volume_sectors;

    /* —— 40 上下文 —— */
    stfs_meta_context_t   mctx;
    stfs_meta_handle_slot_t *slots;
    uint8_t *st_scratch;
    uint32_t st_scratch_bytes;   /* 实际分配的簇工作区字节数（★判据② 收尾：按合并窗口给足） */
    uint8_t *bmp_words;
    uint8_t *stage;
    uint8_t *obj_scratch;
    uint8_t *io_scratch;      /* 批读 staging（256 KiB；NULL ⇒ 逐块读） */
    uint8_t *rows;            /* --rows：主体表行内存（调用方给，见裁定 §1 ②） */
    uint32_t rows_wanted;     /* --rows N：0 = 用默认（暂存区主体槽） */
    uint8_t *pack_scratch;    /* --pack on：关闭时收纳用的**整包镜像**缓冲（B2 §16.4；默认 NULL = 不收纳） */
    use_alloc_t alloc;
    stfs_handle_t volume;
    int mounted;
    int mounted_ro;
    /*
     * ★ 本次操作里 `path_resolve()` 打开过的目录句柄（2026-11-13）。
     * 为什么要有：`path_resolve` 每解析一层就 `dir_open_child()` 一个目录句柄，而**老跑法是
     * 一次一进程**（泄漏被进程退出掩盖）。批处理（`batch`）在同一进程里连做上千个操作时，
     * 第 64 个操作起就开始 rc=1（`USE_SLOT_CAP`）。
     * 这里只**记账不回收**：真正的回收点由调用方决定（`use_release_dirs`），
     * 因为有的调用方要拿返回的父句柄继续用（`fo.dir = parent`）。
     */
    stfs_handle_t         opened_dirs[16];
    uint32_t              opened_dir_n;
} use_vol_t;

/* B5：坏道区间 → 簇跨度（实现见下文"真机守卫"节；此处前置声明，供分配器重建调用） */
static stfs_status_t use_bad_range_setup(use_vol_t *v);

/* ------------------------------------------------- 包 70 分配器：宿主侧接线 */

/**
 * 坏道判据适配：把 30 层的**逐簇**权威判据转成包 70 要的 `(cookie, cluster, out_bad)`。
 * 返回值语义：1 = 判据可用；0 = **查不到** —— 30 层明说"位图不可用时**不猜**，调用方
 * 一律当查不到处理，**不得**当成'不坏'"（`storage.h`）。这里原样照办，不做"猜好"。
 */
static uint8_t use_bad_query(void *cookie, uint64_t cluster, uint8_t *out_bad)
{
    use_vol_t *v = (use_vol_t *)cookie;
    uint32_t bad = 0u;
    stfs_status_t rc;

    /*
     * B5：`--bad-lba/--bad-count` 圈出的出厂坏道区在**工具侧**就是"已知坏"——
     * 与 30 层位图给出的是同一个答案，故直接答"坏"，**不问位图**（问也问不到：
     * 位图是运行时落的，出厂坏道在格式化之前没有任何记录）。
     * 这条走廊的后果正是要的：70 的 init/seal 认为这些簇"已知坏"⇒ R2「坏簇永不可
     * 发出」⇒ **可用簇集天然减去该区间**，且不需要新增第二套权威。
     * `--bad-carve off`（仅 L2 负对照）时故意不挖，好让"落进去"这条缺陷可见。
     */
    if (v != NULL && v->bad_carve != 0u && v->bad_c1 > v->bad_c0 &&
        cluster >= v->bad_c0 && cluster < v->bad_c1) {
        if (out_bad != NULL) {
            *out_bad = 1u;
        }
        return 1u;
    }

    if (v == NULL || out_bad == NULL) {
        return 0u;
    }
    /* B8：簇号域已是库级 u64（30 层的逐簇判据同样收 stfs_cluster_t）⇒ 不再自设 u32
     * 闸门；越界/位图不可用一律由 30 层返回非 OK ⇒ 下面按"查不到"处理（绝不当"好"）。 */
    rc = stfs_st_cluster_is_bad(v->mctx.storage_handle, (stfs_cluster_t)cluster, &bad);
    if (rc != STFS_OK) {
        return 0u;                       /* NOT_SUPPORTED / 越界 ⇒ 查不到（不当"好"） */
    }
    *out_bad = (bad != 0u) ? 1u : 0u;
    return 1u;
}

/**
 * 把**已用簇数**回报给包 30（`stfs_st_space_set_used`）—— INV-8 闸门的唯一数据源。
 *
 * 为什么必须由**这里的胶水**回报，包 70 不能自己调：
 *   1) 70 的上下文里只有状态位图与计数，**没有 30 的 storage_handle**，它连"包 30 存在"都不该知道 ——
 *      依赖方向固定为低编号 → 高编号（70 → 30 会是反向依赖边，`stfs_pkg.py` 的依赖检查会红）；
 *   2) 30 又**不维护位图**（"空闲空间是包 70 的权威"，`30/storage.h` 原文）⇒ 只有同时看得见
 *      分配器与存储句柄的**胶水**能把两边对上账；放在任何一侧都会造出第二份权威。
 *
 * 口径：`已用簇数 × 簇大小`（字节）；`reserved_bytes` 传 0 —— 保留线由 30 按 capacity 自己算，
 *       胶水不另造一份保留口径（§14.4 一个事实只有一份数字）。
 * 失败语义：查不到分配器 / 没有 30 句柄 ⇒ **什么都不写**（宁可留旧水位，也不写一个假数字）。
 */
static void use_report_space(use_vol_t *v)
{
    uint64_t used = 0u;
    uint64_t total = 0u;

    if (v == NULL || v->alloc.ready == 0u || v->mctx.storage_handle == STFS_HANDLE_INVALID) {
        return;
    }
    if (stfs_blk_alloc_space(USE_ALLOC_CTX(v), &used, &total) != STFS_BLK_OK) {
        return;
    }
    {
        /* `emergency_used_bytes` 是 40 记的"借用保留"额：本层**不归零**（那是第二份权威）。 */
        stfs_st_space_t sp;
        uint64_t emergency = 0u;

        memset(&sp, 0, sizeof(sp));
        sp.struct_size = (uint32_t)sizeof(sp);
        if (stfs_st_space_query(v->mctx.storage_handle, &sp) == STFS_OK) {
            emergency = sp.emergency_used_bytes;
        }
        (void)stfs_st_space_set_used(v->mctx.storage_handle,
                                     used * (uint64_t)v->cluster_size, emergency);
    }
}

/* ★2026-12-03 只读取证：追加快路计数器（定义在 40-元数据引擎/file.c，仅诊断用途）。 */
extern unsigned long long g_stfs_dbg_fast_applied;
extern unsigned long long g_stfs_dbg_fast_fallback;
extern unsigned long long g_stfs_dbg_map_blocks;
/* 读路径三个开关（读定位 / 读交付批 / 读前逐块验证）**不在这里手写 extern**：
 * 公开声明在 `40-元数据引擎/meta.h` 的 C3 开关段。原来手写 extern 时，签名一改
 * 编译期不报警、链接期才炸；更糟的是 C 的隐式声明能让它静默编过 ⇒ 块边界等于没有
 * （`docs/SPLIT-RULES.md`：块与块之间严格走 API）。 */

/* INV-8 水位对照（定义在后面；`cmd_putfile` 先用到） */
static void use_print_inv8(use_vol_t *v, const char *tag);

static stfs_status_t use_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                        stfs_cluster_t *out_cluster)
{
    use_vol_t *v = (use_vol_t *)cookie;
    uint64_t at = 0u;
    stfs_blk_status_t st;

    if (v == NULL || out_cluster == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v->alloc.ready == 0u) {
        /* 只读挂载/尚未重建 ⇒ 如实"做不到"，绝不按位图猜一段出来（R1/R7）。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (purpose != (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL &&
        purpose != (uint32_t)STFS_BLK_ALLOC_PURPOSE_EMERGENCY) {
        return STFS_ERR_INVALID_ARG;      /* 用途只认 0/1（与 30 层同值），不猜 */
    }
    st = stfs_blk_alloc_reserve(USE_ALLOC_CTX(v), (uint64_t)count, purpose, &at);
    if (st == STFS_BLK_ERR_NO_FREE) {
        v->alloc.busy_fail += 1u;
        return STFS_ERR_NO_SPACE;         /* "放不下"如实回报（不越额、不伪造） */
    }
    if (st != STFS_BLK_OK) {
        return STFS_ERR_INVALID_ARG;      /* 坏道/未就绪/越界：明确报错，不发簇 */
    }
    *out_cluster = (stfs_cluster_t)at;
    v->alloc.last_alloc_ns = (uint64_t)use_now_ns(NULL);   /* 6-α：冷却闸门的"最后一次发簇"时刻 */
    use_report_space(v);   /* INV-8：分配之后立刻把已用量回报给 30（不然闸门读的是死水位） */
    return STFS_OK;
}

/**
 * 回收：先走包 70 的 `release`（只认**本会话发出过**的区间）；若区间是**重建登记**的
 * （水印以下的既有对象/上一会话的表分片，不属于本会话），`release` 会如实拒绝
 * （`ERR_NOT_HELD`）—— 此时改走 §8.3 的**授权通道**：`hold(RECLAIM)` 把该簇标回
 * "已用（本分配器持有）"，再 `unhold` 撤销持有 ⇒ 该簇回到空闲、可被重新发出。
 *
 * 为什么这不是"绕路"：40 说"这个区间不再被引用了"是**提交后**的事实（`file_data_relayout`
 * 先换指针、后释放旧链；表分片同理），即"无引用"的**真凭据**；本适配器只是把这条凭据
 * 翻译成分配器认的动作。**绝不**凭猜测批量清空重建区（那正是 R1 禁止的第二套权威）。
 * 逐簇做：混合区间（一部分本会话发出、一部分重建登记）也能各自走对通道。
 */
static stfs_status_t use_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    use_vol_t *v = (use_vol_t *)cookie;
    uint32_t i;

    if (v == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v->alloc.ready == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    for (i = 0u; i < count; i++) {
        uint64_t c = (uint64_t)cluster + (uint64_t)i;
        stfs_blk_status_t st = stfs_blk_alloc_release(USE_ALLOC_CTX(v), c, 1u);

        if (st == STFS_BLK_ERR_NOT_HELD) {
            /* 重建登记的区间：授权通道（hold → unhold）才是"标回空闲"的合法路径。 */
            if (stfs_blk_alloc_hold(USE_ALLOC_CTX(v), c, 1u,
                                    (uint32_t)STFS_BLK_ALLOC_PURPOSE_RECLAIM) != STFS_BLK_OK) {
                v->alloc.free_reject += 1u;
                return STFS_ERR_INVALID_ARG;
            }
            if (stfs_blk_alloc_unhold(USE_ALLOC_CTX(v), c, 1u) != STFS_BLK_OK) {
                v->alloc.free_reject += 1u;
                return STFS_ERR_INVALID_ARG;
            }
            v->alloc.free_via_hold += 1u;
        } else if (st != STFS_BLK_OK) {
            v->alloc.free_reject += 1u;
            return STFS_ERR_INVALID_ARG;
        }
    }
    use_report_space(v);   /* INV-8：释放之后同样回报（否则闸门永远按"最满的那一刻"判） */
    return STFS_OK;
}

/** 簇状态通道（40 的 E4 → 宿主 query_states）：0 = 空闲 / 2 = 已用（同值约定）。 */
static stfs_status_t use_query_states(void *cookie, uint64_t first_cluster, uint32_t count,
                                      uint8_t *out_states)
{
    use_vol_t *v = (use_vol_t *)cookie;
    stfs_cluster_state_t *tmp;
    uint32_t i;

    if (v == NULL || out_states == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v->alloc.ready == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    tmp = (stfs_cluster_state_t *)malloc((size_t)count * sizeof(*tmp));
    if (tmp == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), first_cluster, count, tmp) != STFS_BLK_OK) {
        free(tmp);
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < count; i++) {
        out_states[i] = (tmp[i] == STFS_CLUSTER_FREE) ? 0u : 2u;
    }
    free(tmp);
    return STFS_OK;
}

/**
 * 已用量回报（`meta.h` 的 `space_used`）：只做**状态可见**（40 只把它写进
 * `status.space_reported` 与用量字段，**不**参与分配决策 ⇒ 接了不会改行为）。
 * 单位是字节，故乘簇大小；紧急保留的已用单独一问（这里如实报 0：本工具不发紧急簇，
 * 若发过则由 70 的用途区分决定 —— 目前 40 只用 NORMAL）。
 */
static stfs_status_t use_space_used(void *cookie, uint64_t *out_used_bytes,
                                    uint64_t *out_emergency_used_bytes)
{
    use_vol_t *v = (use_vol_t *)cookie;
    uint64_t used = 0u;
    uint64_t total = 0u;

    if (v == NULL || out_used_bytes == NULL || out_emergency_used_bytes == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v->alloc.ready == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (stfs_blk_alloc_space(USE_ALLOC_CTX(v), &used, &total) != STFS_BLK_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_used_bytes = used * (uint64_t)v->cluster_size;
    *out_emergency_used_bytes = 0u;
    (void)total;   /* 容量由 30 的几何回答；这里只回"已用"（口径见 meta.h） */
    return STFS_OK;
}

/* ══════════════════════════════════════════════════════════════════════════
 * B2 步骤 6-α：**pack 面**（加性、默认关）= 关闭时收纳 + 死包整包归还
 *
 * 两条通道**只从 CLI 打开**（默认 off ⇒ 接入前行为逐字不变）：
 *   · `--pack on` ⇒ 装 `mctx.pack_scratch`（容量 = `STFS_META_PACK_SPACE_BYTES(payload)`）
 *     ⇒ 关闭文件时 40 先尝试一次 `stfs_meta_pack_absorb()`（把够格的小文件收进一个 pack）；
 *   · 同一次打开 ⇒ 装 `mctx.host.release_cooled`（pack 死包整段归还的**唯一落点**）。
 * 为什么必须一起装：5-γ 的挂点规定"未接线 ⇒ `STFS_ERR_NOT_SUPPORTED` 且一个簇都不放"
 * ⇒ 只开收纳不接归还，每次 pack 重建都**如实报错**（不静默，但收纳路径不可用）。
 *
 * 归还回调的形状（**组合，不是第二套实现**）：
 *   ① 实测两量：`idle_ms` = 自本卷**上一次成功发簇**以来的时长（同机相对量）；
 *      `usage_ratio_permille` = 包 70 `stfs_blk_alloc_space()` 的 used/total 千分比；
 *   ② 阈值**只从 40 给的 `gate` 来**（即 `mctx.cooling_gate`，由 CLI 填；工具不自定阈值）；
 *   ③ 判词由包 70 的**唯一实现** `stfs_cooling_gate_eval()` 给出（同函数、同入参）；
 *      它报"入参非法"（阈值缺省 / require_both 越界）⇒ 本工具**原样上浮**
 *      `STFS_ERR_INVALID_ARG` 且一个簇都不放 —— 0 **不是**"冷却期 0"，如实拒绝；
 *   ④ `reusable == 0`（没冷透）**不是错误**：`*out_reusable = 0` 且一个簇都不放。70 的
 *      **分配器面**没有 DELAYED 档 ⇒ 本工具的口径是"本次不放、下次重建再问"（空间不变，
 *      经 `alloc info`/`alloc states` 可观测）；
 *   ⑤ 冷透才归还，且**归还动作复用同一份 `use_free_clusters()`**（它已含"上一会话登记
 *      的区间须走 §8.3 授权通道 hold→unhold"这条既有判据）——本回调只**加闸门**；
 *   ⑥ 逐次记账（`pack_release: calls/cooled/hot/bad/clusters`），命令末尾如实打印。
 * ══════════════════════════════════════════════════════════════════════════ */
static int      g_pack_on = 0;                 /* --pack on|off（默认 off） */
static int      g_pack_batch = 0;              /* --pack-batch：写后显式调用 batch（默认 off） */
static uint32_t g_pack_every = 0u;             /* --pack-every N：写后批量收纳触发面（默认 0=关） */
extern stfs_status_t stfs_meta_pack_absorb_batch(stfs_handle_t volume, uint8_t *image, uint32_t image_bytes,
                                                  uint32_t max_members, uint32_t *out_members);
extern stfs_status_t stfs_meta_pack_batch_config(stfs_handle_t volume, uint32_t every);
extern stfs_status_t stfs_meta_pack_batch_status(stfs_handle_t volume, uint32_t *out_every,
                                                 uint32_t *out_pending, uint32_t *out_runs,
                                                 uint32_t *out_members);
/* ★判据② 收尾：**顺序请求合并**开关（--reqmerge on|off；默认 off = 库内默认 0）。
 * 为什么工具要自己的入口：库的开关是进程级全局函数，而判据要的是"同一条命令、同一份镜像、
 * 开关前后两个读数" —— 没有 CLI 入口就只能另编一个程序来对照，"同一份镜像"就说不清了。 */
static int      g_reqmerge = 0;
/* ★task-127（判据② 第二半）：**提交窗口写合并**开关（--wcwin on|off；默认 off = 30 层
 *   一条指令都不执行、读数与改前逐字相同）。窗口的"能装几簇"由 --scratch-kb 决定：
 *   默认档（34 簇工作区）⇒ staging 33 簇；--scratch-kb 0 ⇒ staging 0 ⇒ begin 不生效。 */
static int      g_wcwin = 0;
/* ★判据②（工具侧档位）：--io-batch-kb N 把 40 的**批写预算**钉住（0 = 未给 ⇒ 40 用自己的保守 8 簇）。
 * 为什么需要它：生产写路径的顺序数据写在 40 走 `stfs_st_write_clusters_headed`（自带 staging =
 * io_scratch），**根本不经 30 的 `stfs_st_write`** ⇒ 30 的请求合并开关对 `putpat` 一点作用都没有
 * （实测：只开 --reqmerge，1 MiB 仍是 writes=52）。而这里的预算决定"一次设备写覆盖几簇"：
 * 默认 **128 KiB**（= 驱动 `STFS_WIN_IO_BATCH_BYTES` 的既有口径，不是新数）；显式
 * `--io-batch-kb 0` = 不写这个字段 ⇒ 40 回落 8 簇，读数与改前逐字相同（回退口径）。 */
#define STFS_USE_IO_BATCH_DEFAULT_KB 128u   /* 与 windows-driver/stfs_win.c 的 STFS_WIN_IO_BATCH_BYTES 同值 */
static uint32_t g_io_batch_kb = STFS_USE_IO_BATCH_DEFAULT_KB;   /* 0 = 关（逐字回到改前的 8 簇） */
/* 1 = 显式给了 `--io-batch-kb N`：除设定预算外，还钉住 putfile 的速率动态调整（与 STFS_IO_BATCH_KB 同义）。
 * 默认值**不**设这一位：putfile 本来就从 128 KiB 起步再按速率调，钉住它会改变 putfile 的行为。 */
static int      g_io_batch_pin = 0;
/* ★判据②（调用方内存预算档位）：--scratch-kb N 决定给 30 的簇工作区多大。
 *   -1 = 未给 ⇒ 按 30 的 `STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE` 给足（默认，含 staging）；
 *    0 = 关回 1 簇（改前行为；写合并因 staging=0 自动退回逐簇 —— 这是「开关关掉 ⇒ 读数逐字
 *        回到 257」的调用方侧对照，证明闸门就在这块内存上）；
 *    N = N KiB（不足 1 簇按 1 簇算）。上限 1024 KiB，防「拷来一个巨大的数」把宿主内存吃光。
 * 为什么需要它：合并要调用方 `cluster_scratch_bytes > cluster_size`，这个数只能由调用方决定；
 * 没有 CLI 入口就无法在同一份镜像上做「预算足/不足」的 A/B。 */
static int      g_scratch_kb = -1;
/* ★批 1-①：映射校验范围开关（--map-scope range|full）。0=range（默认）、1=full（改前行为） */
static int      g_map_scope_full = 0;
static uint64_t g_cool_idle_ms = 1u;           /* --cool-idle-ms（0 = 未给定 ⇒ 闸门如实 BADARG） */
static uint64_t g_cool_usage_permille = 1000u; /* --cool-usage-permille（0 = 未给定） */
static uint32_t g_cool_require_both = 1u;      /* --cool-require-both 0|1（0 = 或；负对照入口） */
static uint64_t g_pack_calls = 0u;
static uint64_t g_pack_cooled = 0u;
static uint64_t g_pack_hot = 0u;
static uint64_t g_pack_bad = 0u;
static uint64_t g_pack_freed_clusters = 0u;

/** 空置时长（毫秒）：自本卷上一次**成功发簇**以来（同机相对量，跨机不可比 —— 与 70 同口径）。 */
static uint64_t use_idle_ms(const use_vol_t *v)
{
    uint64_t now;

    if (v->alloc.last_alloc_ns == 0u) {
        /* 本会话从未发簇 ⇒ 没有更早的实测点：按"久未使用"给（不是编一个精确数字）。 */
        return UINT64_MAX / 2u;
    }
    now = (uint64_t)use_now_ns(NULL);
    if (now <= v->alloc.last_alloc_ns) {
        return 0u;
    }
    return (now - v->alloc.last_alloc_ns) / UINT64_C(1000000);
}

static stfs_status_t use_release_cooled(void *cookie, stfs_cluster_t cluster, uint32_t count,
                                        uint64_t file_id, uint32_t kind,
                                        const stfs_meta_cooling_gate_t *gate,
                                        uint8_t *out_reusable)
{
    use_vol_t *v = (use_vol_t *)cookie;
    stfs_cooling_gate_t g70;
    uint64_t used = 0u, total = 0u;
    uint8_t reusable = 0u;
    stfs_blk_status_t bs;
    stfs_status_t crc;

    if (v == NULL || gate == NULL || out_reusable == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 身份只在留痕/诊断里有意义；本工具的记账面按**区间**记（不按成员）⇒ 明确不使用它。 */
    (void)file_id;
    g_pack_calls += 1u;
    /* 认**两种**类别（2026-11-11 T36，lib-40 报 B10 归还面）：
     *   · STFS_META_RELEASE_KIND_DEAD_PACK    = 整包死包（5-γ 的唯一实物）
     *   · STFS_META_RELEASE_KIND_DELETED_FILE = 回收站清扫 / 真删的归还（B10 的归还面）
     * 原先只认死包 ⇒ 40 把 DELETED_FILE 递进来时这里返回 INVALID_ARG，40 如实上浮，
     * 该次清扫的簇**不归还**（不静默，但也没脚印）。别的类别仍是越界调用 ⇒ 明确红，不猜语义。 */
    if (kind != (uint32_t)STFS_META_RELEASE_KIND_DEAD_PACK &&
        kind != (uint32_t)STFS_META_RELEASE_KIND_DELETED_FILE) {
        g_pack_bad += 1u;
        return STFS_ERR_INVALID_ARG;
    }
    memset(&g70, 0, sizeof(g70));
    g70.idle_ms = use_idle_ms(v);
    if (stfs_blk_alloc_space(USE_ALLOC_CTX(v), &used, &total) == STFS_BLK_OK && total != 0u) {
        g70.usage_ratio_permille = (used * 1000u) / total;
    } else {
        g70.usage_ratio_permille = 1000u;   /* 问不到 ⇒ 按"满"算：偏保守 ⇒ 不放（不猜成空闲） */
    }
    g70.idle_threshold_ms = gate->idle_threshold_ms;
    g70.usage_threshold_permille = gate->usage_threshold_permille;
    g70.require_both = gate->require_both;
    bs = stfs_cooling_gate_eval(&g70, &reusable);   /* 包 70 的唯一闸门实现 */
    if (bs != STFS_BLK_OK) {
        g_pack_bad += 1u;
        return STFS_ERR_INVALID_ARG;   /* 闸门判"入参非法"⇒ 上浮；一个簇都不放 */
    }
    *out_reusable = reusable;          /* 先回填判词：无论放不放，这都是"真答案" */
    if (reusable == 0u) {
        g_pack_hot += 1u;
        return STFS_OK;                /* 没冷透：本次不放（空间不变，可经 alloc 面观测） */
    }
    crc = use_free_clusters(cookie, cluster, count);   /* 归还动作的唯一实现（含授权通道） */
    if (crc != STFS_OK) {
        g_pack_bad += 1u;
        return crc;                    /* 明确失败，不谎报"已归还" */
    }
    g_pack_cooled += 1u;
    g_pack_freed_clusters += (uint64_t)count;
    return STFS_OK;
}

/**
 * 读写挂载**之后**再判一次坏道（此时 30 句柄可写 ⇒ 位图分片淘汰时落盘能成功 ⇒ 判据完整）。
 *
 * 为什么必须补这一刀：只读预挂载窗口里 30 层的分片缓存只有 `STFS_ST_BITMAP_CACHE_SLOTS`
 * （= 8）个槽，扫描整卷会跨几十个分片，淘汰**脏片**要落盘 —— 只读挂载下被
 * `stfs_st_write_allowed` 拒（`storage_badsector.c` 的 `st_slot_alloc` → `st_slot_persist`），
 * 于是 seal 只能**显式授权降级**（可见、留痕）。这里用可写句柄把**真实坏簇**找回来，
 * 并把"分配器还当空闲"的坏簇经 §8.3 的**授权通道** `hold(RECLAIM)` 标回已用 ——
 * 它们从此不在空闲池里（`states` 报"已用"），R2 的先验否决在本会话内真正生效。
 */
static void use_alloc_bad_recheck(use_vol_t *v)
{
    uint64_t c;
    uint64_t scanned = 0u;
    uint64_t nbad = 0u;
    uint64_t held = 0u;
    uint64_t unknown = 0u;
    uint64_t would_hand_out = 0u;

    if (v == NULL || v->alloc.ready == 0u) {
        return;
    }
    /* ★默认**不**全卷扫描（15M 簇 ≈ 48 s）；要扫必须显式 --deep-scan。 */
    if (g_deep_scan == 0) {
        printf("bad-recheck: skipped（默认关闭全卷扫描；需要时加 --deep-scan；"
               "nclusters=%llu）\n", (unsigned long long)v->alloc.nclusters);
        return;
    }
    /* 活①：扫**整卷**（原来从水印起扫 ⇒ 水印以下的坏簇漏判）。 */
    for (c = 0u; c < v->alloc.nclusters; c++) {
        stfs_cluster_state_t st = STFS_CLUSTER_FREE;
        uint8_t b = 0u;

        scanned++;
        if ((scanned % 1000000u) == 0u && v->alloc.nclusters != 0u) {
            printf("bad-recheck: scanned=%llu/%llu (%.0f%%)\n",
                   (unsigned long long)scanned, (unsigned long long)v->alloc.nclusters,
                   100.0 * (double)scanned / (double)v->alloc.nclusters);
            fflush(stdout);
        }
        if (use_bad_query(v, c, &b) == 0u) {
            unknown++;
            continue;
        }
        if (b == 0u) {
            continue;
        }
        nbad++;
        if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), c, 1u, &st) != STFS_BLK_OK) {
            continue;
        }
        if (st != STFS_CLUSTER_FREE) {
            continue;                       /* 已不在空闲池（seal 已标掉或已被发出） */
        }
        would_hand_out++;
        if (stfs_blk_alloc_hold(USE_ALLOC_CTX(v), c, 1u,
                                (uint32_t)STFS_BLK_ALLOC_PURPOSE_RECLAIM) == STFS_BLK_OK) {
            held++;
        }
    }
    printf("bad-recheck: scanned=%llu bad=%llu would_hand_out=%llu held_out_of_pool=%llu "
           "unknown=%llu（可写句柄下判据完整；坏簇经 hold 标回已用，不再出现在空闲池）\n",
           (unsigned long long)scanned, (unsigned long long)nbad,
           (unsigned long long)would_hand_out, (unsigned long long)held,
           (unsigned long long)unknown);
    if (would_hand_out != held) {
        fprintf(stderr, "bad-recheck: 有 %llu 个坏簇未能标回已用（hold 被拒）——"
                        "空闲池里可能含坏簇，如实上报。\n",
                (unsigned long long)(would_hand_out - held));
    }
}

/* -------------------------------- 活①：精确重建（按盘上真相**逐区间**记账）-------- */

/* 前置声明：`rc_name` 的定义在本函数之后（它把 40 的状态码转成可读名）。 */
static const char *rc_name(stfs_status_t rc);


/** "精确记账"的可见统计（`use_walk_note` 累加；最后如实打印，不静默）。 */
typedef struct {
    uint64_t calls;        /* `note_extent` 调用次数 */
    uint64_t clusters;     /* 记账覆盖的簇数 */
    uint64_t created;      /* 本次真正从"空闲"置为"已用"的簇数 */
    uint64_t already;      /* 记到"已用"上的簇数（幂等：区间重叠改走逐簇回退） */
    uint64_t overlaps;     /* 触发整段 OVERLAP、改走逐簇回退的区间次数 */
    uint64_t fails;        /* 记账失败次数（> 0 ⇒ 调用方拒绝读写挂载） */
} use_note_stat_t;

/* S2：40 层 used-walker 的 70 分配器消费者。布局解释不再在工具中重复。 */
typedef struct { use_vol_t *v; use_note_stat_t *st; } use_walk_cookie_t;
static stfs_status_t use_walk_note(void *cookie, stfs_cluster_t first, uint32_t count, uint32_t kind)
{
    use_walk_cookie_t *w = (use_walk_cookie_t *)cookie;
    const char *what = (kind == STFS_META_USED_RESERVED) ? "保留区" :
                       (kind == STFS_META_USED_TABLE_ROOT) ? "表根" :
                       (kind == STFS_META_USED_TABLE_SHARD) ? "主体分片" :
                       (kind == STFS_META_USED_SNAPSHOT_ROOT) ? "快照根" :
                       (kind == STFS_META_USED_SUBVOL_ROOT) ? "子卷根" :
                       (kind == STFS_META_USED_FILE_MAP) ? "文件映射块" :
                       (kind == STFS_META_USED_FILE_DATA) ? "文件数据段" :
                       (kind == STFS_META_USED_PACK) ? "pack对象" : "主体对象";
    uint64_t i; stfs_blk_status_t bs;
    if (count == 0u) return STFS_OK;
    if (first >= w->v->alloc.nclusters || count > w->v->alloc.nclusters - first) {
        fprintf(stderr, "alloc-truth: %s 越界（first=%llu count=%u nclusters=%llu）\n", what,
                (unsigned long long)first, (unsigned)count,
                (unsigned long long)w->v->alloc.nclusters);
        w->st->fails++; return STFS_ERR_CORRUPT;
    }
    w->st->calls++; w->st->clusters += count;
    bs = stfs_blk_alloc_note_extent(USE_ALLOC_CTX(w->v), first, count);
    if (bs == STFS_BLK_OK) { w->st->created += count; return STFS_OK; }
    if (bs != STFS_BLK_ERR_OVERLAP) { fprintf(stderr, "alloc-truth: %s 记账失败：%d\n", what, (int)bs); w->st->fails++; return STFS_ERR_CORRUPT; }
    w->st->overlaps++;
    for (i=0u;i<count;i++) { w->st->calls++; bs=stfs_blk_alloc_note_extent(USE_ALLOC_CTX(w->v), first+i, 1u); if(bs==STFS_BLK_OK)w->st->created++; else if(bs==STFS_BLK_ERR_OVERLAP)w->st->already++; else {w->st->fails++;return STFS_ERR_CORRUPT;} }
    return STFS_OK;
}

/**
 * 按盘上真相**重建**包 70 分配器：`init` → 逐区间精确记账 → `seal`。
 *
 * 为什么必须在**只读预挂载窗口内**调用：`seal` 的坏道先验否决要问 30 层的逐簇判据，
 * 而那个句柄由 40 的卷打开持有 —— 一旦 `stfs_meta_volume_close` 就没有权威可问了。
 * 顺序：只读挂载 → 算水印 → **重建（精确记账）+seal** → 关卷 → 清只读标志 → 读写挂载。
 * 水印 `wm` 此处仅作**诊断量**保留（`[0, wm)` 不再是记账集合）。
 * 返回 0 = 就绪（`v->alloc.ready = 1`）。
 */
static int use_alloc_rebuild(use_vol_t *v, uint64_t wm)
{
    stfs_blk_alloc_options_t o;
    stfs_blk_alloc_diag_t dg;
    stfs_blk_status_t st;
    uint64_t need_ctx;
    uint32_t flags = 0u;
    uint64_t wm_clamped;

    if (v == NULL) {
        return 1;
    }
    need_ctx = stfs_blk_alloc_ctx_bytes(NULL);
    if (need_ctx > (uint64_t)sizeof(v->alloc.ctx_words)) {
        fprintf(stderr, "包 70 上下文需要 %llu B，本工具只给了 %llu B（不硬塞，如实失败）\n",
                (unsigned long long)need_ctx,
                (unsigned long long)sizeof(v->alloc.ctx_words));
        return 1;
    }
    v->alloc.scratch_bytes = (uint32_t)STFS_BLK_ALLOC_SCRATCH_BYTES(v->alloc.nclusters);
    v->alloc.scratch = (uint8_t *)malloc((size_t)v->alloc.scratch_bytes + 1u);
    if (v->alloc.scratch == NULL) {
        fprintf(stderr, "宿主内存不足：包 70 分配器状态表（%u B）\n",
                (unsigned)v->alloc.scratch_bytes);
        return 1;
    }
    /*
     * 先**扫一遍**判据可用性：只读预挂载窗口里 30 层的位图分片缓存只有
     * `STFS_ST_BITMAP_CACHE_SLOTS`（= 8）个槽，而扫描整卷会跨几十个分片 ⇒ 淘汰**脏片**
     * 需要落盘，只读挂载下 `stfs_st_write_allowed` 会拒（`storage_badsector.c` 的
     * `st_slot_alloc`/`st_slot_persist`）⇒ 后半卷"查不到"。这里如实计数，并据此
     * **显式授权降级**（可见 + 留痕；`diag.degraded_no_bad` 会报 1）。
     * 真实坏簇不丢：RW 挂载后再用可写句柄复判一次（`use_alloc_bad_recheck`）。
     */
    /*
     * B5：坏道区间 → **簇跨度**的反查必须放在这里（只读挂载之后、init/seal 之前）：
     *   · 30 的簇→LBA 映射只有 open 之后才成立（cluster_count 由 30 自己算）；
     *   · seal 的 R2「坏簇永不可发出」要在 init 的坏道先验里看到这段区间。
     */
    if (use_bad_range_setup(v) != 0) {
        return 1;
    }
    wm_clamped = (wm < v->alloc.nclusters) ? wm : v->alloc.nclusters;
    {
        uint64_t c;
        uint64_t known = 0u, unknown = 0u;
        double t_bad0 = use_now_s();

        /*
         * 扫**整卷**（活①：原来从水印起扫，水印以下的坏簇漏判 ⇒ 可能被发出去）。
         * 精确记账已经不再依赖水印 ⇒ 判据可用性也必须覆盖水印以下。
         */
        if (g_deep_scan == 0) {
            /* ★默认不整卷扫（与 bad-recheck 同一纪律）：如实按“判据不可用”授权降级，
             *   并给出 badcheck_s（mount 代价里不能再藏一条 34 s 的遍历）。 */
            unknown = v->alloc.nclusters;
            printf("bad-check: skipped（默认关闭；--deep-scan 才整卷查坏道判据）\n");
        } else {
            for (c = 0u; c < v->alloc.nclusters; c++) {
                uint8_t b = 0u;

                if (use_bad_query(v, c, &b) != 0u) { known++; } else { unknown++; }
            }
        }
        if (unknown != 0u) {
            flags |= (uint32_t)STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD;
            v->alloc.bad_unavailable = 1u;
        } else {
            v->alloc.bad_unavailable = 0u;
        }
        printf("bad-check: 判据可用 %llu 簇 / 查不到 %llu 簇（区间 [0, %llu) 整卷）⇒ %s  badcheck_s=%.3f\n",
               (unsigned long long)known, (unsigned long long)unknown,
               (unsigned long long)v->alloc.nclusters,
               (unknown != 0u) ? "显式授权降级 ALLOW_UNKNOWN_BAD（可见、留痕）"
                               : "seal 走 R2 先验否决（判据完整）",
               use_now_s() - t_bad0);
    }

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.total_clusters = v->alloc.nclusters;
    o.first_cluster = 0u;                      /* 分配器管整卷（簇号 = 卷内簇号） */
    o.cluster_size = v->cluster_size;
    o.scratch = v->alloc.scratch;
    o.scratch_bytes = v->alloc.scratch_bytes;
    o.flags = flags;
    /* R8：代次由**调用方**给 —— 用总账 txn_id（"重建发生在哪一代提交之后"）。
     * 不自己造代次来源（分配器不落盘），也不留死档位表。 */
    o.rebuild_epoch = (uint64_t)v->mctx.ledger.txn_id;
    o.is_bad_cluster = use_bad_query;
    o.bad_cookie = v;

    st = stfs_blk_alloc_init(USE_ALLOC_CTX(v), &o);
    if (st != STFS_BLK_OK) {
        fprintf(stderr, "包 70 分配器 init 失败：%d（几何/容量/内存不合规）\n", (int)st);
        return 1;
    }
    v->alloc.wm = wm_clamped;                  /* 仅诊断量：不再是记账集合 */
    {
        use_note_stat_t note;
        use_walk_cookie_t wc;
        stfs_meta_used_extent_stats_t ws;
        stfs_status_t wr;
        memset(&note, 0, sizeof(note));
        wc.v = v; wc.st = &note;
        memset(&ws, 0, sizeof(ws)); ws.struct_size = (uint32_t)sizeof(ws);
        wr = stfs_meta_alloc_walk_used(v->volume, use_walk_note, &wc, &ws);
        if (wr != STFS_OK || note.fails != 0u) {
            fprintf(stderr, "包 70 分配器精确记账未过：walker rc=%d failures=%llu ——不静默、不猜，拒绝读写挂载。\n",
                    (int)wr, (unsigned long long)note.fails);
            return 1;
        }
        printf("alloc-truth: 40 walker extents=%u clusters=%llu note 调用=%llu 覆盖=%llu（新置=%llu 已记=%llu 重叠=%llu）\n",
               (unsigned)ws.extents, (unsigned long long)ws.clusters,
               (unsigned long long)note.calls, (unsigned long long)note.clusters,
               (unsigned long long)note.created, (unsigned long long)note.already,
               (unsigned long long)note.overlaps);
    }
    st = stfs_blk_alloc_seal(USE_ALLOC_CTX(v));
    if (st != STFS_BLK_OK) {
        /* 如实红：R2/R6 的自查没过就不许发簇（尤其"判据查不到且未授权"）。 */
        fprintf(stderr, "包 70 分配器 seal 失败：%d（R2/R6 自查未过）——分配器不可用，拒绝写入。\n",
                (int)st);
        return 1;
    }
    memset(&dg, 0, sizeof(dg));
    dg.struct_size = (uint32_t)sizeof(dg);
    if (stfs_blk_alloc_diag(USE_ALLOC_CTX(v), &dg) == STFS_BLK_OK) {
        printf("alloc(70-F): epoch=%llu total=%llu used=%llu free=%llu marked_bad=%llu "
               "degraded=%u flags=0x%x\n",
               (unsigned long long)dg.rebuild_epoch,
               (unsigned long long)dg.total_clusters,
               (unsigned long long)dg.used_clusters,
               (unsigned long long)dg.free_clusters,
               (unsigned long long)dg.bad_marked_clusters,
               (unsigned)dg.degraded_no_bad, (unsigned)dg.flags_seen);
    }
    v->alloc.ready = 1u;
    return 0;
}

/* ---------------------------------------------------------------- 小工具 */

static const char *rc_name(stfs_status_t rc)
{
    switch (rc) {
    case STFS_OK: return "OK";
    case STFS_ERR_IO_BAD: return "IO_BAD";   /* 伪装坏簇块注入（测试设施，-140） */
    case STFS_ERR_NOT_SUPPORTED: return "NOT_SUPPORTED";
    case STFS_ERR_NOT_FOUND: return "NOT_FOUND";
    case STFS_ERR_INVALID_ARG: return "INVALID_ARG";
    case STFS_ERR_INVALID_HANDLE: return "INVALID_HANDLE";
    case STFS_ERR_NO_SPACE: return "NO_SPACE";
    case STFS_ERR_ACCESS_DENIED: return "ACCESS_DENIED";
    case STFS_ERR_READ_ONLY: return "READ_ONLY";
    case STFS_ERR_CORRUPT: return "CORRUPT";
    case STFS_ERR_NAME_CONFLICT: return "NAME_CONFLICT";
    case STFS_ERR_NAME_INVALID: return "NAME_INVALID";
    case STFS_ERR_IS_DIR: return "IS_DIR";
    case STFS_ERR_NOT_DIR: return "NOT_DIR";
    case STFS_ERR_DIR_NOT_EMPTY: return "DIR_NOT_EMPTY";
    case STFS_ERR_ALREADY_EXISTS: return "ALREADY_EXISTS";
    case STFS_ERR_RECOVERY_REQUIRED: return "RECOVERY_REQUIRED";
    case STFS_ERR_BUFFER_TOO_SMALL: return "BUFFER_TOO_SMALL";
    case STFS_ERR_TIMEOUT: return "TIMEOUT";
    case STFS_ERR_TXN_CONFLICT: return "TXN_CONFLICT";
    case STFS_ERR_TXN_TOO_LARGE: return "TXN_TOO_LARGE";
    case STFS_ERR_INTEGRITY_UNCERTAIN: return "INTEGRITY_UNCERTAIN";
    case STFS_ERR_NOT_MOUNTED: return "NOT_MOUNTED";
    case STFS_ERR_SUBJECT_FROZEN: return "SUBJECT_FROZEN";
    case STFS_ERR_LEDGER_PRIMARY_CORRUPT: return "LEDGER_PRIMARY_CORRUPT";
    case STFS_ERR_INTERRUPTED: return "INTERRUPTED";
    case STFS_ERR_LEDGER_SECONDARY_CORRUPT: return "LEDGER_SECONDARY_CORRUPT";
    default: return "OTHER";
    }
}

static void rc_print(const char *what, stfs_status_t rc)
{
    printf("  %-22s rc=%d (%s)%s\n", what, (int)rc, rc_name(rc),
           (rc == STFS_OK) ? "  [OK]" : "  [FAILED]");
}

/* 确定性非零模式：前 16 B 是唯一标记（含 seed），其后为哈希流。 */
static void pat_fill(uint8_t *buf, uint64_t n, uint32_t seed)
{
    uint64_t i;
    for (i = 0u; i < n; i++) {
        uint64_t x = i * UINT64_C(2654435761) + (uint64_t)seed * UINT64_C(40503) + UINT64_C(12345);
        x ^= (x >> 13); x ^= (x >> 7); x *= UINT64_C(0x9E3779B97F4A7C15);
        buf[i] = (uint8_t)((x >> 17) & 0xffu);
    }
    if (n >= USE_PAT_MAGIC_LEN) {
        memcpy(buf, USE_PAT_MAGIC, USE_PAT_MAGIC_LEN);
        buf[12] = (uint8_t)(seed & 0xffu);
        buf[13] = (uint8_t)((seed >> 8) & 0xffu);
        buf[14] = (uint8_t)((seed >> 16) & 0xffu);
        buf[15] = (uint8_t)((seed >> 24) & 0xffu);
    }
}

/* ---------------------------------------------------------------- 介质打开 */


/* ==========================================================================
 * B5 真机：坏道区间（`--bad-lba / --bad-count`）+ 设备级守卫
 *
 * 三条纪律：
 *   ① **区间换算只做一次**：绝对 LBA → 卷内簇区间 [c0,c1)，由 `use_bad_range_setup()`
 *      在卷视图建成之后、任何挂载之前算好；之后所有人只读 c0/c1（不各算一遍）。
 *   ② **"不得被分配"靠既有机制**：`use_bad_query()` 对该区间答"坏" ⇒ 70 的 init/seal
 *      按 R2「坏簇永不可发出」把这些簇标为已用 ⇒ 可用簇集天然减去它（不新增第二权威）。
 *   ③ **"落进去=实现缺陷"靠设备级守卫**：包装介质设备的 read/write，任何落进该区间的
 *      读写都计数并**如实**返回 IO 错误（真盘上设备自己会错；离线自测用同一路径模拟）。
 *      L2 负对照**有意**打进去的次数记在 `bad_io_expected`，多一次都算红。
 * ========================================================================== */

/** 守卫包装器 -> 卷上下文（**单线程宿主工具**；不碰 device.cookie，避免破坏其它回调）。 */
static use_vol_t *g_badguard_vol = NULL;

/* ★伪装坏簇块（测试设施，默认关）：落进注入范围的设备 I/O 返回**专用错误码**，
 *   让上层能区分“坏道”与普通失败。错误码本地定义；30/70 接线时按同值 (-140) 纳入公共枚举。 */
#ifndef STFS_ERR_IO_BAD
#define STFS_ERR_IO_BAD (-140)
#endif
static uint64_t g_inject_lba = UINT64_MAX;
static uint64_t g_inject_count = 0ull;
static uint64_t g_inject_hits = 0ull;
/* ★I/O 计数（测量放大：每次小写都数一笔） */
static int g_dbg_io = 0;
static uint64_t g_dbg_wr = 0ull, g_dbg_rd = 0ull;
static uint64_t g_dbg_wbytes = 0ull, g_dbg_rbytes = 0ull;
static uint64_t g_dbg_wmax = 0ull, g_dbg_rmax = 0ull;   /* 单次设备请求的最大字节（STFS_DEBUG_IO） */

static int use_inject_overlap(uint64_t lba, uint32_t count)
{
    if (g_inject_count == 0ull) { return 0; }
    if ((uint64_t)count == 0ull) { return 0; }
    return (lba < (g_inject_lba + g_inject_count) && g_inject_lba < (lba + (uint64_t)count)) ? 1 : 0;
}

/** 区间 [lba, lba+count) 是否与坏道区间相交（纯算术；count 为 0 ⇒ 不相交）。 */
static int use_bad_io_overlap(const use_vol_t *v, uint64_t lba, uint32_t count)
{
    uint64_t end;

    if (v == NULL || v->bad_count == 0u || count == 0u) {
        return 0;
    }
    end = lba + (uint64_t)count;
    if (end < lba) {
        return 1;                        /* 回绕 ⇒ 当成相交（fail closed） */
    }
    return (lba < v->bad_lba + v->bad_count && end > v->bad_lba) ? 1 : 0;
}

/** 把"落进坏道区间"记账并打一行（读/写同口径：**如实**报错，绝不返回看起来对的数据）。 */
static stfs_status_t use_bad_io_refuse(use_vol_t *v, const char *kind, uint64_t lba,
                                       uint32_t count, uint32_t *done, uint32_t *timed_out)
{
    if (done != NULL) {
        *done = 0u;
    }
    if (timed_out != NULL) {
        *timed_out = 0u;
    }
    v->bad_io_hits++;
    fprintf(stderr, "bad-range: %s lba=%llu count=%u **落在坏道区间** "
                    "[%llu, +%llu) ⇒ 如实 IO 错误（命中 #%llu）\n",
            kind, (unsigned long long)lba, (unsigned)count,
            (unsigned long long)v->bad_lba, (unsigned long long)v->bad_count,
            (unsigned long long)v->bad_io_hits);
    return STFS_ERR_TIMEOUT;             /* 与真实设备读写超时/介质错误同一出口 */
}


static stfs_status_t use_guard_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                    uint8_t *buf, uint32_t timeout_ms,
                                    uint32_t *sectors_done, uint32_t *timed_out)
{
    use_vol_t *v = g_badguard_vol;

    (void)dev;
    if (use_inject_overlap(lba, count) != 0) {
        g_inject_hits++;
        if (g_inject_hits <= 20u) {
            printf("inject_hit: op=READ lba=%llu count=%u rc=%d (IO_BAD)\n",
                   (unsigned long long)lba, (unsigned)count, (int)STFS_ERR_IO_BAD);
        }
        if (sectors_done != NULL) { *sectors_done = 0u; }
        if (timed_out != NULL) { *timed_out = 0u; }
        return STFS_ERR_IO_BAD;
    }
    if (use_bad_io_overlap(v, lba, count) != 0) {
        return use_bad_io_refuse(v, "READ", lba, count, sectors_done, timed_out);
    }
    {
        stfs_status_t _rc = v->mdev_raw.read_sectors(&v->mdev_raw, lba, count, buf, timeout_ms,
                                                     sectors_done, timed_out);
        if (g_dbg_io != 0 && _rc == STFS_OK) {
            uint64_t _b = (uint64_t)count * 512ull;

            g_dbg_rd++;
            g_dbg_rbytes += _b;
            if (_b > g_dbg_rmax) { g_dbg_rmax = _b; }
        }
        return _rc;
    }
}

static stfs_status_t use_guard_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                     const uint8_t *buf, uint32_t timeout_ms,
                                     uint32_t *sectors_done, uint32_t *timed_out)
{
    use_vol_t *v = g_badguard_vol;

    (void)dev;
    if (use_inject_overlap(lba, count) != 0) {
        g_inject_hits++;
        if (g_inject_hits <= 20u) {
            printf("inject_hit: op=WRITE lba=%llu count=%u rc=%d (IO_BAD)\n",
                   (unsigned long long)lba, (unsigned)count, (int)STFS_ERR_IO_BAD);
        }
        if (sectors_done != NULL) { *sectors_done = 0u; }
        if (timed_out != NULL) { *timed_out = 0u; }
        return STFS_ERR_IO_BAD;
    }
    if (use_bad_io_overlap(v, lba, count) != 0) {
        return use_bad_io_refuse(v, "WRITE", lba, count, sectors_done, timed_out);
    }
    {
        stfs_status_t _rc = v->mdev_raw.write_sectors(&v->mdev_raw, lba, count, buf, timeout_ms,
                                                      sectors_done, timed_out);
        if (g_dbg_io != 0 && _rc == STFS_OK) {
            uint64_t _b = (uint64_t)count * 512ull;

            g_dbg_wr++;
            g_dbg_wbytes += _b;
            if (_b > g_dbg_wmax) { g_dbg_wmax = _b; }
        }
        return _rc;
    }
}

/**
 * 给介质设备装上守卫（在 `carrier_view()` **之前**装 —— 偏移视图会按值复制设备描述符，
 * 晚装就漏掉偏移路径）。
 */
static void use_badguard_install(use_vol_t *v)
{
    if (v == NULL || v->mdev.read_sectors == NULL || v->mdev.write_sectors == NULL) {
        return;
    }
    if (v->bad_count == 0u && g_inject_count == 0u && g_dbg_io == 0) {
        return;                          /* 既没坏道区间、也没注入 ⇒ 一个函数指针都不换 */
    }
    v->mdev_raw = v->mdev;
    g_badguard_vol = v;
    v->mdev.read_sectors = use_guard_read;
    v->mdev.write_sectors = use_guard_write;
    v->mdev_wrapped = 1u;
    printf("bad-range: 设备守卫已装（区间 [%llu, +%llu) 扇区；落进去的读写一律如实报错）\n",
           (unsigned long long)v->bad_lba, (unsigned long long)v->bad_count);
}

/**
 * 绝对 LBA → **卷内簇区间**（唯一换算点）。要求 `carrier_view()` 已建好
 * （`volume_sectors` 有值）。区间完全落在卷外 ⇒ 拒（那是操作者给错了参数，不是场景）。
 */
static stfs_status_t use_bad_range_setup(use_vol_t *v)
{
    uint64_t cs;
    uint64_t vol_end;
    uint64_t c;
    uint64_t first = UINT64_MAX;
    uint64_t last = 0u;
    uint64_t hits = 0u;
    stfs_status_t rc;

    if (v->bad_count == 0u) {
        return STFS_OK;                  /* 未启用 */
    }
    if (v->bad_lba == 0ull) {
        fprintf(stderr, "bad-range: --bad-lba/--bad-count 必须成对给出且非 0\n");
        return STFS_ERR_INVALID_ARG;
    }
    vol_end = v->start_lba + v->volume_sectors;
    if (v->bad_lba >= vol_end) {
        fprintf(stderr, "bad-range: 区间起点 LBA %llu 落在卷外（卷 = [%llu, +%llu)）\n",
                (unsigned long long)v->bad_lba, (unsigned long long)v->start_lba,
                (unsigned long long)v->volume_sectors);
        return STFS_ERR_INVALID_ARG;
    }
    if (v->bad_lba + v->bad_count > vol_end) {
        fprintf(stderr, "bad-range: 区间尾部 LBA %llu 越过卷末 %llu ⇒ 拒（不夹取）\n",
                (unsigned long long)(v->bad_lba + v->bad_count),
                (unsigned long long)vol_end);
        return STFS_ERR_INVALID_ARG;
    }
    cs = (uint64_t)(v->cluster_size / USE_SECTOR > 0u ? v->cluster_size / USE_SECTOR : 1u);
    /*
     * **簇 → LBA 的换算归包 30**（storage.h 第 15 节：唯一实现点 stfs_st_cluster_lba()）。
     * 不能自己用 (lba-start)/簇扇区 —— 30 的簇空间是**按段**铺的（跳过了位图分片），
     * 线性除法会算到错误的簇（实测差 6 万多个簇）。
     *
     * 真盘上 cluster_count 可达 ~2.4 亿 ⇒ **不能线性扫**：映射按段线性且整体单调，
     * 故先二分找"第一个与区间相交的簇"，再向后扫到区间之外（区间 16 MiB ⇒ 至多几千簇）。
     */
    {
        uint64_t lo = 0u, hi = (uint64_t)v->mctx.storage.cluster_count;

        while (lo < hi) {
            uint64_t mid = lo + (hi - lo) / 2u;
            uint64_t rel = 0u;

            rc = stfs_st_cluster_lba(&v->mctx.storage, (stfs_cluster_t)mid, &rel);
            if (rc != STFS_OK) {
                return rc;
            }
            if (v->start_lba + rel + cs > v->bad_lba) {
                hi = mid;
            } else {
                lo = mid + 1u;
            }
        }
        for (c = lo; c < (uint64_t)v->mctx.storage.cluster_count; c++) {
            uint64_t rel = 0u;
            uint64_t abs_lba;

            rc = stfs_st_cluster_lba(&v->mctx.storage, (stfs_cluster_t)c, &rel);
            if (rc != STFS_OK) {
                return rc;
            }
            abs_lba = v->start_lba + rel;
            if (abs_lba >= v->bad_lba + v->bad_count) {
                break;
            }
            if (abs_lba + cs <= v->bad_lba) {
                continue;                /* 理论上不会走到（二分已定位），防御性保留 */
            }
            if (first == UINT64_MAX) {
                first = c;
            }
            last = c;
            hits++;
        }
    }
    if (first == UINT64_MAX || hits == 0u) {
        fprintf(stderr, "bad-range: 该 LBA 区间**没有落在任何簇上**（卷内无对应簇）⇒ 拒\n");
        return STFS_ERR_INVALID_ARG;
    }
    v->bad_c0 = first;
    v->bad_c1 = last + 1u;
    printf("bad-range: LBA [%llu, +%llu) ⇒ 卷内簇 [%llu, %llu)（命中 %llu 簇 / 跨度 %llu 簇；"
           "cluster=%u = %llu 扇区，start_lba=%llu）%s\n",
           (unsigned long long)v->bad_lba, (unsigned long long)v->bad_count,
           (unsigned long long)v->bad_c0, (unsigned long long)v->bad_c1,
           (unsigned long long)hits, (unsigned long long)(v->bad_c1 - v->bad_c0),
           (unsigned)v->cluster_size, (unsigned long long)cs,
           (unsigned long long)v->start_lba,
           (v->bad_carve != 0u) ? " ⇒ **从可用簇集挖掉**" : " ⇒ 不挖（L2 负对照）");
    return STFS_OK;
}

static stfs_status_t carrier_open_image(use_vol_t *v)
{
    stfs_status_t rc;

    /* 同一条守卫：--image 不许指向设备/卷（否则真机双身份护栏被整体绕过）。 */
    if (stfs_phys_path_is_device_like(v->image_path) != 0) {
        fprintf(stderr, "已拒绝：--image 指向的是设备/卷而非镜像文件（%s）\n", v->image_path);
        v->exit_code = 4u;
        return STFS_ERR_ACCESS_DENIED;
    }
    rc = stfs_sp_user_open(v->image_path, &v->uctx, &v->mdev, &v->mhandle);
    if (rc != STFS_OK) {
        fprintf(stderr, "打开镜像介质失败（%s，rc=%d）：%s\n", rc_name(rc), (int)rc, v->image_path);
        return rc;
    }
    /* ★第二道防线（事实判据）：字符串闸可能被等价写法绕过 ⇒ 打开后按句柄再判一次。 */
    if (stfs_sp_user_handle_is_device(v->uctx.os_handle) != 0) {
        (void)stfs_sp_user_close(v->mhandle);
        v->mopen = 0;
        fprintf(stderr, "已拒绝：--image 句柄最终路径是卷/设备而非普通文件（判据来源=handle-volume）\n");
        v->exit_code = 4u;
        return STFS_ERR_ACCESS_DENIED;
    }
    v->mopen = 1;
    if (v->uctx.capacity_sectors == 0u) {
        fprintf(stderr, "介质容量未知：%s\n", v->image_path);
        return STFS_ERR_INVALID_ARG;
    }
    printf("medium: image=%s  sectors=%llu (%llu MiB)  read_only=%u\n",
           v->image_path, (unsigned long long)v->uctx.capacity_sectors,
           (unsigned long long)(v->uctx.capacity_sectors * USE_SECTOR / (1024u * 1024u)),
           (unsigned)v->uctx.read_only);
    return STFS_OK;
}

/*
 * 物理盘：**盘号显式 → 只读核身 → B5 三件套 + 既有判据 → 才两阶段打开**。
 * 一条都不能跳过；且**全部判据都在 `stfs_phys_open()` 之前**（因此"判据不中"时
 * 一个可写句柄都不存在）。
 *
 * `--selftest-identity "..."`：身份用**注入值**、介质用**文件镜像**（离线自测；本进程
 * 不打开任何物理设备），但走的是**同一条判定与装配路径** —— 这正是自测有意义的前提。
 */
static stfs_status_t carrier_open_phys(use_vol_t *v)
{
    stfs_phys_verdict_t verdict;
    stfs_phys_verdict_t b5;
    stfs_status_t rc;
    uint32_t env_ok;
    uint32_t flag_ok;
    uint64_t want_bytes;
    uint32_t want_sector;

    env_ok = (uint32_t)stfs_phys_env_destructive_ok();
    flag_ok = (v->erase_ack != 0u) ? 1u : 0u;
    /* ★只读命令不要求“我知道这会擦盘”：身份闸仍照旧（防认错盘），双确认只防误写。 */
    if (v->readonly_cmd != 0u) { env_ok = 1u; flag_ok = 1u; }

    verdict = stfs_phys_disk_allowed(v->disk_no);
    if (verdict != STFS_PHYS_ALLOW) {
        fprintf(stderr, "拒绝：%s（%s）\n", stfs_phys_verdict_name(verdict),
                stfs_phys_verdict_why(verdict));
        v->exit_code = 3u;
        return STFS_ERR_ACCESS_DENIED;
    }
    memset(&v->ident, 0, sizeof(v->ident));
    if (v->selftest_identity != NULL) {
        if (v->image_path == NULL) {
            fprintf(stderr, "--selftest-identity 必须与 --image <文件镜像> 同用"
                            "（注入身份只替换**身份**，介质仍是文件）\n");
            v->exit_code = 2u;
            return STFS_ERR_INVALID_ARG;
        }
        if (stfs_phys_identity_parse(v->selftest_identity, &v->ident) != STFS_OK) {
            fprintf(stderr, "自测身份解析失败（格式："
                            "N|MODEL|SERIAL|SIZE_BYTES[@SECTOR_BYTES]|PARTITIONS|ISBOOT|ISSYSTEM"
                            "|STFS_PARTS|PART_RANGES[|start:sectors]...）\n");
            v->exit_code = 2u;
            return STFS_ERR_INVALID_ARG;
        }
        printf("selftest: **自测模式**（介质 = 文件镜像 \"%s\"；本进程**不打开任何物理设备**）\n",
               v->image_path);
        printf("selftest: 身份为**注入值**（--selftest-identity），不是设备实测\n");
        stfs_phys_identity_dump("selftest", &v->ident);
        stfs_phys_size_evidence_dump("size", &v->ident);
    } else {
        rc = stfs_phys_identify(v->disk_no, &v->ident);   /* **只读**，零写 */
        if (rc != STFS_OK) {
            fprintf(stderr, "核身失败（rc=%d %s）：盘 %u。未提权/被占用/非 Windows 都会在这里失败。"
                            "**未写任何字节、未开可写句柄**\n",
                    (int)rc, rc_name(rc), (unsigned)v->disk_no);
            v->exit_code = 4u;
            return rc;
        }
        stfs_phys_identity_dump("phys", &v->ident);
        stfs_phys_size_evidence_dump("size", &v->ident);
    }

    /*
     * B5 形状期望：**默认就是这块授权盘的身份**（931.51 GiB / 512 B）。
     * 显式 `--expect-bytes/--expect-sector-size` 可覆盖；覆盖了就按覆盖值判（不夹取）。
     * 这条默认值的意义：`--disk N` 模式对**别的盘**天然不合形状 ⇒ 第二道身份锁。
     */
    /* ★真机默认不再假设 931.51 GiB：未显式给 ⇒ UINT64_MAX（自动：用设备自报值，
     *   并由 b5 做“ioctl size vs 分区表上界”的内部交叉校验）；显式给 ⇒ 硬比对。 */
    want_bytes = (v->expect_bytes_given != 0u) ? v->expect_bytes : UINT64_MAX;
    want_sector = (v->expect_sector != 0u) ? v->expect_sector : STFS_PHYS_REALDISK_EXPECT_SECTOR;
    stfs_phys_expect_dump("expect", v->disk_no, v->expect_serial);
    stfs_phys_expect_dump_realdisk("expect-b5", v->disk_no, v->expect_serial, v->expect_model,
                                   want_bytes, want_sector, env_ok, flag_ok);

    /*
     * ★#24-B1：`--count-sectors auto` 在这里落成**具体扇区数**（介质自 start_lba 起的剩余容量）。
     *   为什么必须在这里：① 范围式护栏（`stfs_phys_guard_range`）判的是"声明范围是否完整落在盘内"，
     *   它要的是真实长度；数值 0 在它那里是"未给" ⇒ 直接 DENY。② 此刻只读核身（ident）已到手，
     *   没有任何句柄被打开、零字节写入 —— 解析 auto 不改变"判据都在 opens 之前"这条纪律。
     */
    if (v->count_sectors_auto != 0u) {
        uint64_t disk_sectors = (v->ident.size_known != 0u)
                                    ? (v->ident.size_bytes / (uint64_t)USE_SECTOR)
                                    : 0ull;
        uint64_t remain = (disk_sectors > v->start_lba) ? (disk_sectors - v->start_lba) : 0ull;

        v->count_sectors_decl = remain;
        printf("count-sectors: auto ⇒ %llu 扇区（介质 %llu 扇区，start_lba=%llu ⇒ 剩余容量；"
               "判据不变：范围必须完整落在盘内）\n",
               (unsigned long long)remain, (unsigned long long)disk_sectors,
               (unsigned long long)v->start_lba);
    }

    /* ① 底座（范围式 / 分区式两种形态，各自实现，语义一字不改） */
    verdict = (v->range_only != 0u)
                  ? stfs_phys_guard_range(&v->ident, v->disk_no, v->expect_serial,
                                          v->start_lba, v->count_sectors_decl, 1u)
                  : stfs_phys_guard(&v->ident, v->disk_no, v->expect_serial,
                                    v->allow_stfs_part);
    printf("guard: %s —— %s\n", stfs_phys_verdict_name(verdict),
           stfs_phys_verdict_why(verdict));
    if (stfs_phys_verdict_is_allow(verdict) == 0) {
        fprintf(stderr, "guard: **判据不中 ⇒ 立即中止**（未开可写句柄、未写任何字节）\n");
        v->exit_code = 4u;
        return STFS_ERR_ACCESS_DENIED;
    }
    /* ② B5 三件套（与底座**同一份纯函数**；范围式底座也走这里） */
    b5 = stfs_phys_b5_checks(&v->ident, v->expect_serial, v->expect_model, want_bytes,
                             want_sector, env_ok, flag_ok);
    printf("guard(B5): %s —— %s\n", stfs_phys_verdict_name(b5),
           stfs_phys_verdict_why(b5));
    if (b5 != STFS_PHYS_ALLOW) {
        fprintf(stderr, "guard(B5): **三件套不中 ⇒ 立即中止**（未开可写句柄、未写任何字节）\n");
        v->exit_code = 4u;
        return STFS_ERR_ACCESS_DENIED;
    }
    printf("guard(B5): 三件套全中（序列号/型号**逐字节** == 期望；形状 %llu B / %u B 扇区；"
           "双确认 env=1 ∧ flag=1）\n",
           (unsigned long long)want_bytes, (unsigned)want_sector);

    /* ③ 判据全中之后才开**写**句柄 */
    if (v->selftest_identity != NULL) {
        rc = carrier_open_image(v);
        if (rc != STFS_OK) {
            v->exit_code = 1u;
            return rc;
        }
        printf("selftest: 介质为文件镜像；**真盘写入未执行**（本模式只验证判定与装配路径）\n");
        return STFS_OK;
    }
    rc = stfs_phys_open(v->disk_no, &v->uctx, &v->mdev, &v->mhandle);
    if (rc == STFS_OK) {
        /* ★TOCTOU：写句柄打开后，用同一盘号重读身份并全量比对（防热插拔/盘号复用写错盘）。 */
        stfs_phys_identity_t id2;
        stfs_status_t irc;

        memset(&id2, 0, sizeof(id2));
        irc = stfs_phys_identify(v->disk_no, &id2);
        if (irc != STFS_OK || stfs_phys_identity_same(&v->ident, &id2) == 0) {
            (void)stfs_phys_close(v->mhandle);
            v->mopen = 0;
            fprintf(stderr, "TOCTOU：open 后身份与核身时不一致 ⇒ 中止（未写任何字节）\n");
            v->exit_code = 4u;
            return STFS_ERR_ACCESS_DENIED;
        }
        printf("guard: open 后身份全量复核一致（serial/model/size/sector/boot/system）\n");
    }
    if (rc != STFS_OK) {
        fprintf(stderr, "以读写方式打开物理盘失败（rc=%d %s）\n", (int)rc, rc_name(rc));
        v->exit_code = 1u;
        return rc;
    }
    v->mopen = 1;
    printf("medium: disk=%u serial=%s  sectors=%llu (%llu MiB)\n",
           (unsigned)v->disk_no, v->ident.serial_known ? v->ident.serial : "(unknown)",
           (unsigned long long)v->uctx.capacity_sectors,
           (unsigned long long)(v->uctx.capacity_sectors * USE_SECTOR / (1024u * 1024u)));
    return STFS_OK;
}

/**
 * 建立**卷视图**：`start_lba == 0` ⇒ 直接复用介质设备（既有语义，逐字节不变）；
 * 否则经包 20 的偏移包装（对齐不合法 ⇒ 明确失败，绝不自动取整）。
 *
 * ★#24-B1：**"0" 的两种含义必须分开**。
 *   · `start_lba == 0`：卷在介质起点 —— 合法值，走"复用介质设备"这条既有路径（不变）；
 *   · "用户有没有给 --start-lba"：只看 `start_lba_given`（参数是否出现），**不看值**。
 *   改前这两个问题共用一个 0 哨兵 ⇒ 每次显式给 `--start-lba 0` 都会打印假警告，
 *   而那条警告是"整盘误格式化会 LEDGER_SECONDARY_CORRUPT"的唯一提示 —— 假警告会训练用户忽略它。
 */
static stfs_status_t carrier_view(use_vol_t *v)
{
    if (v->start_lba == 0u) {
        v->vdev = v->mdev;
        v->vhandle = v->mhandle;
        /* count_sectors_decl == 0 现在**只**来自显式 `auto`（数值 0 在参数解析处就被拒），
         * 所以这里不再承担"0 = 未给"的哨兵职责。 */
        v->volume_sectors = (v->count_sectors_decl != 0u &&
                             v->count_sectors_decl < v->uctx.capacity_sectors)
                                ? v->count_sectors_decl
                                : v->uctx.capacity_sectors;
        printf("view:   no-offset（LBA 0 = 介质起点）volume_sectors=%llu\n",
               (unsigned long long)v->volume_sectors);
        /* ★2026-11-09（两次踩坑后加的硬提示）：带分区的整盘必须给 --start-lba，
         * 否则整卷按 LBA 0 起算 ⇒ 总账位置全错 ⇒ 报 LEDGER_SECONDARY_CORRUPT
         * （现场：Linux 侧 MBR start_lba=2048 的镜像不给 start-lba 必然复现）。
         * ★#24-B1：只在**真的没给**时打 —— 显式给 0 是合法调用，不该吃这条警告。 */
        if (v->start_lba_given == 0u) {
            printf("警告:   未给 --start-lba ⇒ 按 LBA 0 当卷起点。"
                   "**带分区的整盘必须给 --start-lba <分区起始LBA>**，"
                   "否则会误报 LEDGER_SECONDARY_CORRUPT（不是盘坏）\n");
        }
        return STFS_OK;
    }
    {
        stfs_sp_placement_t pl;
        stfs_status_t rc;
        memset(&pl, 0, sizeof(pl));
        pl.struct_size = (uint32_t)sizeof(pl);
        pl.device_block_size = v->device_block_size;
        pl.start_byte_offset = v->start_lba * (uint64_t)USE_SECTOR;
        pl.cluster_size = v->cluster_size;
        rc = stfs_sp_offset_attach(&v->mdev, &pl, &v->octx, &v->vdev, &v->vhandle);
        if (rc != STFS_OK) {
            fprintf(stderr,
                    "偏移包装失败（rc=%d %s）：start_lba=%llu block=%u cluster=%u —— "
                    "对齐/越界不合法一律拒绝，不自动取整。\n",
                    (int)rc, rc_name(rc), (unsigned long long)v->start_lba,
                    (unsigned)v->device_block_size, (unsigned)v->cluster_size);
            return rc;
        }
        v->wrapped = 1;
        v->volume_sectors = v->octx.capacity_sectors;
        /* 偏移包装只到**介质末尾**；而 StFS 卷只占**分区**那么多。
         * 不夹住的话，簇空间会伸到分区之外（真盘上 = 写到别的分区里去）。
         * ⇒ 调用方声明的分区长度取 min 后才是可信的卷容量。 */
        if (v->count_sectors_decl != 0u && v->count_sectors_decl < v->volume_sectors) {
            printf("view:   --count-sectors %llu 夹住卷容量 %llu（分区之外不属本卷）\n",
                   (unsigned long long)v->count_sectors_decl,
                   (unsigned long long)v->volume_sectors);
            v->volume_sectors = v->count_sectors_decl;
        }
        printf("view:   start_lba=%llu  volume_sectors=%llu (%llu MiB)  block=%u  [stfs_sp_offset_attach]\n",
               (unsigned long long)v->start_lba,
               (unsigned long long)v->volume_sectors,
               (unsigned long long)(v->volume_sectors * USE_SECTOR / (1024u * 1024u)),
               (unsigned)v->device_block_size);
    }
    return STFS_OK;
}

/* ---------------------------------------------------------------- 卷上下文 */

/* ------------------------------------------------- T15b：R-b 日志接线（宿主编排层） *
 * 为什么要宿主做：40 提交点的日志回调**由装配层注册**（meta.h `stfs_meta_journal_hook_t`），
 * 装配层在本仓库的角色由本工具承担。`--journal-wire` 一开，**读写**挂载成功后立即：
 *   ① 打开 50 日志层（借用同一份 40/30 上下文，与 checkpoint 同源）；
 *   ② 根日志区头记录不存在则**首建**（D0 格式化只登记 root_log_cluster，不写头）；
 *      ［演进注（2026-10-10，mkfs 日志区批次）：上句的**现况**已变——`d0_mkfs` 现在按 50 的
 *      布局写入空日志区头（`mk_init_root_journal()`，见同批次 3️⃣ 提交），故本「首建」在
 *      `d0_mkfs` 产出卷上**已不可达**；保留它是为了 `--no-journal` 卷与旧卷。上句原文
 *      一字未改，只在此就近追加。］
 *   ③ `stfs_meta_journal_bind()` + `stfs_meta_journal_set_commit_hook()`（桥 = 50 的
 *      `stfs_journal_wire_meta_commit`，签名与回调类型逐字相同 ⇒ 不需要适配层）。
 * 此后**任何**既有写命令的每一次元数据提交都会经回调落一条日志条目：不新增第二份写路径，
 * 不改既有命令的判据，也不动库内默认行为（未开本位 ⇒ 回调未注册 ⇒ 逐字不变）。
 */
static stfs_journal_context_t g_wire_jctx;
static uint8_t               *g_wire_scratch = NULL;
static uint32_t               g_pin_io_batch = 0u;   /* STFS_IO_BATCH_KB 给了值 ⇒ 钉住批写预算 */
static uint32_t               g_wire_on = 0u;       /* --journal-wire：显式要求接线 */
static uint32_t               g_wire_active = 0u;   /* 已挂上（rw 挂载成功） */
static uint32_t               g_wire_before = 0u;   /* 接线瞬间根日志区的条目数（观测基线） */

static stfs_status_t wire_attach(use_vol_t *v);     /* 实现见 T15 段（use_journal_open 之后） */
static void          wire_detach(use_vol_t *v);

/* ------------------------------------------------- T15c：未写窗口宿主观测面（只读） *
 * ④ 只读核对配套：30 层"未写窗口"表是**内存态**（跨进程不存在），且实测
 * `stfs_meta_object_free()`（40 释放路径）**不清窗口** ⇒ 陈旧/重叠条目会活到
 * 下一次分配（再分配时 `stfs_st_mark_unwritten` 二次登记 ⇒ 窗口重叠）。
 * 这里只**观测**：条目数、退化"按需写零"次数、每条窗口区间；不改库、不改判据。
 */
static uint32_t g_dump_unwritten = 0u;   /* --dump-unwritten：操作结束时打印窗口表 */

static void unwritten_dump(use_vol_t *v, const char *when)
{
    stfs_st_context_t *st;
    uint32_t i;
    uint32_t live = 0u;

    if (g_dump_unwritten == 0u) {
        return;
    }
    st = stfs_st_ctx_of(v->mctx.storage_handle);
    if (st == NULL) {
        printf("unwritten_dump: when=%s ctx=NULL（30 上下文未装配）\n", when);
        return;
    }
    /*
     * 如实：`unwritten_n` **不等于**"有效窗口数" —— 消费掉整段后条目残留为
     * `first=f+1, count=0` 的**墓碑**（storage.c:1267），要等下一次
     * `stfs_st_mark_unwritten` 里的 coalesce 才压实（storage.c:1345-1354）。
     * 所以这里同时报"count>0 的有效条数"，否则读数会被墓碑骗。
     */
    for (i = 0u; i < st->unwritten_n && i < STFS_ST_UNWRITTEN_MAX; i++) {
        if (st->unwritten[i].count != 0u) {
            live++;
        }
    }
    printf("unwritten_dump: when=%s unwritten_n=%u live=%u fallback_zero=%u\n",
           when, (unsigned)st->unwritten_n, (unsigned)live,
           (unsigned)st->unwritten_fallback_zero);
    for (i = 0u; i < st->unwritten_n && i < STFS_ST_UNWRITTEN_MAX; i++) {
        printf("unwritten_dump:   [%u] first=%llu count=%llu range=[%llu, %llu)%s\n",
               (unsigned)i,
               (unsigned long long)st->unwritten[i].first,
               (unsigned long long)st->unwritten[i].count,
               (unsigned long long)st->unwritten[i].first,
               (unsigned long long)(st->unwritten[i].first + st->unwritten[i].count),
               (st->unwritten[i].count == 0u) ? "  ← 墓碑（count=0，已失效）" : "");
    }
    if (st->unwritten_n > STFS_ST_UNWRITTEN_MAX) {
        printf("unwritten_dump:   （如实：n=%u > 表容量 %u，只打了前 %u 条）\n",
               (unsigned)st->unwritten_n, (unsigned)STFS_ST_UNWRITTEN_MAX,
               (unsigned)STFS_ST_UNWRITTEN_MAX);
    }
}

/* ★close = 提交：返回值绝不许丢。写路径失败 ⇒ 本命令按失败返回；读路径只告警（无提交语义）。 */
static uint32_t g_close_fail = 0u;
static uint32_t g_vol_close_fail = 0u;
static uint32_t g_cur_write_cmd = 0u;

static void use_close_file(stfs_handle_t h)
{
    stfs_status_t rc;

    if (h == STFS_HANDLE_INVALID) { return; }
    rc = stfs_meta_file_close(h);
    if (rc != STFS_OK) {
        fprintf(stderr, "close(提交) 失败 rc=%d：%s\n", (int)rc,
                (g_cur_write_cmd != 0u) ? "写路径 ⇒ 本命令按失败处理"
                                        : "读路径 ⇒ 仅告警（无提交语义）");
        if (g_cur_write_cmd != 0u) { g_close_fail = 1u; }
    }
}

static void vol_release(use_vol_t *v)
{
    unwritten_dump(v, "release");
    wire_detach(v);
    if (v->mounted) {
        stfs_status_t vrc = stfs_meta_volume_close(v->volume);

        if (vrc != STFS_OK) {
            fprintf(stderr, "volume close(收尾提交) 失败 rc=%d ⇒ 本命令按失败处理\n", (int)vrc);
            g_vol_close_fail = 1u;
        }
        v->mounted = 0;
    }
    free(v->slots);
    free(v->st_scratch);
    free(v->bmp_words);
    free(v->stage);
    free(v->io_scratch);
    v->io_scratch = NULL;
    v->mctx.io_scratch = NULL;
    v->mctx.io_scratch_bytes = 0u;
    free(v->obj_scratch);
    free(v->rows);
    free(v->pack_scratch);
    free(v->alloc.scratch);
    v->slots = NULL; v->st_scratch = NULL; v->bmp_words = NULL;
    v->stage = NULL; v->obj_scratch = NULL; v->rows = NULL;
    v->pack_scratch = NULL; v->alloc.scratch = NULL; v->alloc.ready = 0u;
    if (v->wrapped) {
        {
            stfs_status_t drc = stfs_sp_offset_detach(v->vhandle);   /* 不动底层设备 */
            if (drc != STFS_OK) {
                fprintf(stderr, "offset detach 失败 rc=%d ⇒ 本命令按失败处理\n", (int)drc);
                g_vol_close_fail = 1u;
            }
        }
        v->wrapped = 0;
    }
    if (v->mopen) {
        /* --selftest-identity 时 `kind` 仍是 CARRIER_PHYS（走的是物理盘判定路径），
         * 但介质实际是文件镜像 ⇒ 必须用镜像的关闭入口，否则会把文件句柄当物理句柄关。 */
        {
            stfs_status_t drc = (v->kind == CARRIER_PHYS && v->selftest_identity == NULL)
                                    ? stfs_phys_close(v->mhandle)
                                    : stfs_sp_user_close(v->mhandle);
            if (drc != STFS_OK) {
                fprintf(stderr, "device close 失败 rc=%d ⇒ 本命令按失败处理\n", (int)drc);
                g_vol_close_fail = 1u;
            }
        }
        v->mopen = 0;
    }
    g_badguard_vol = NULL;
}

/** 装配 30/40 上下文（**不挂载**）。分配器起点由调用方在挂载前设定。 */
static stfs_status_t vol_bind(use_vol_t *v)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint32_t i;
    stfs_status_t rc;

    v->cluster_size = (v->cluster_size != 0u) ? v->cluster_size : USE_DEFAULT_CLUSTER;
    v->mctx.struct_size = (uint32_t)sizeof(v->mctx);
    v->mctx.map_validate_scope = (uint8_t)((g_map_scope_full != 0) ? STFS_META_MAP_SCOPE_FULL
                                                                  : STFS_META_MAP_SCOPE_RANGE);
    v->mctx.safepath = (stfs_safepath_v1_t){0};
    rc = stfs_sp_get_safepath_v1(&v->mctx.safepath);
    if (rc != STFS_OK) {
        return rc;
    }

    /*
     * 簇工作区按**合并窗口**给足（★判据② 收尾，2026-12-09）：1 簇基础 + ceil(窗口/载荷) 个
     * 整簇镜像 = 34 簇（4 KiB 簇 ⇒ 139,264 B；比"只给 1 簇"多 135,168 B = 132 KiB）。
     *
     * 为什么不是在工具里写这个数字：窗口是 30 的实现选择（`STFS_ST_REQMERGE_WINDOW_BYTES`），
     * 容量由 30 的宏算 ⇒ 将来窗口变，工具跟着变，不会出现"头里 64 KiB、源里 128 KiB"那种漂移。
     * 多出来的这段**只在开关打开时才被写**（写合并的 staging / 读合并的尾部暂存），
     * 关掉时一个字节都不碰 ⇒ 读数与改前逐字不变。
     * 内存增量有界：34 × cluster_size − cluster_size = 33 × cluster_size（换任何簇大小都成立；
     * 4 KiB ⇒ +135,168 B，64 KiB 簇 ⇒ +2,162,688 B），且与文件大小/卷容量无关（定长，不随 I/O 增长）。
     */
    if (g_scratch_kb < 0) {
        v->st_scratch_bytes = STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(v->cluster_size);
    } else if (g_scratch_kb == 0) {
        v->st_scratch_bytes = v->cluster_size;          /* 关回 1 簇 = 改前行为（staging = 0） */
    } else {
        uint64_t want = (uint64_t)(uint32_t)g_scratch_kb * 1024ull;

        if (want < (uint64_t)v->cluster_size) { want = (uint64_t)v->cluster_size; }
        v->st_scratch_bytes = (uint32_t)want;
    }
    v->st_scratch = (uint8_t *)malloc(v->st_scratch_bytes);
    v->bmp_words = (uint8_t *)malloc((size_t)USE_BMP_SLOTS *
                                     STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->stage = (uint8_t *)malloc(STFS_META_STAGE_BYTES(v->cluster_size - 8u));
    v->obj_scratch = (uint8_t *)malloc(STFS_META_OBJ_SCRATCH_BYTES(v->cluster_size - 8u));
#ifndef STFS_ABLATE_NO_SCRATCH
    v->io_scratch = (uint8_t *)malloc(256u * 1024u);
#else
    /* ★ 消融开关（仅诊断，禁止常规构建）：不提供批读 staging。
     *   起因：chain_e2e 第 81 轮「写调用 OK、盘上块头 CRC 不通过」，而夹具（无 scratch）
     *   跑不到第 81 轮（bump 分配器不复用空间）⇒ 只能在工具里做对照。
     *   判读：关掉 scratch 后若第 81 轮不再失败 ⇒ 根因在批量写路径；仍失败 ⇒ 公共写路径。 */
    v->io_scratch = NULL;
#endif
    v->slots = (stfs_meta_handle_slot_t *)malloc(sizeof(stfs_meta_handle_slot_t) * USE_SLOT_CAP);
    if (v->st_scratch == NULL || v->bmp_words == NULL || v->stage == NULL ||
        v->obj_scratch == NULL || v->slots == NULL) {
        fprintf(stderr, "宿主内存不足\n");
        return STFS_ERR_NO_SPACE;
    }
    if (g_scratch_kb >= 0) {
        uint32_t staging = (v->st_scratch_bytes > v->cluster_size)
                               ? (v->st_scratch_bytes - v->cluster_size) : 0u;

        printf("scratch: %u B（%u 簇；staging %u B = %u 簇）%s\n",
               (unsigned)v->st_scratch_bytes,
               (unsigned)(v->st_scratch_bytes / v->cluster_size),
               (unsigned)staging, (unsigned)(staging / v->cluster_size),
               (staging == 0u) ? "  ⇒ 写合并自动退回逐簇（调用方只给 1 簇）"
                               : "  ⇒ 写合并可吃到 staging");
    }
    /*
     * 主体表**行内存由调用方给**（裁定《容量上限-彻底拆除》§1 ②）：
     * 给了 `--rows N` 就按 N 行分配专用缓冲（`STFS_META_SUBJECT_MIRROR_BYTES`）；
     * 没给则退回默认——暂存区的**主体槽**（4 KiB 簇 ≈ 4193 行）。
     * 这两条路都说明同一件事："整卷能有多少主体/目录条目"由**调用方内存 + 盘空间**决定，
     * 不是实现里的固定上限；装不下时实现如实报 `NO_SPACE`（不静默丢主体）。
     */
    if (v->rows_wanted != 0u) {
        uint64_t rb = (uint64_t)STFS_META_SUBJECT_MIRROR_BYTES(v->rows_wanted);

        if (rb > 0xFFFFFFFFu) {   /* 计数域（字节数）仍是 u32 —— 与簇号域无关 */
            fprintf(stderr, "--rows %u 要求的行内存超出 u32 字节数上限\n",
                    (unsigned)v->rows_wanted);
            return STFS_ERR_INVALID_ARG;
        }
        v->rows = (uint8_t *)malloc((size_t)rb);
        if (v->rows == NULL) {
            fprintf(stderr, "宿主内存不足：主体表行内存 %llu B（%u 行）分配失败\n",
                    (unsigned long long)rb, (unsigned)v->rows_wanted);
            return STFS_ERR_NO_SPACE;
        }
        memset(v->rows, 0, (size_t)rb);
        v->mctx.subject_row_memory = v->rows;
        v->mctx.subject_row_bytes = (uint32_t)rb;
    }
    memset(v->slots, 0, sizeof(stfs_meta_handle_slot_t) * USE_SLOT_CAP);
    /* 句柄空间必须**在挂载之前**装上：dir/file 面见到 NULL 就明确失败（不退化）。 */
    stfs_meta_slots_attach(&v->mctx, v->slots, USE_SLOT_CAP);
    if (v->io_scratch != NULL) {
        v->mctx.io_scratch = v->io_scratch;
        v->mctx.io_scratch_bytes = 256u * 1024u;
    }

    /* 分配器边界：用包 30 的**同一份**默认几何推导（工具不自算几何）。 */
    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    rc = stfs_st_geometry_default(v->volume_sectors, v->cluster_size, &geo);
    if (rc != STFS_OK) {
        fprintf(stderr, "几何推导失败（rc=%d %s）：分区过小或簇大小非法\n", (int)rc, rc_name(rc));
        return rc;
    }
    for (i = 0u; i < geo.segment_count; i++) {
        clusters += geo.segments[i].sectors / (v->cluster_size / USE_SECTOR);
    }
    v->alloc.nclusters = clusters;
    v->alloc.busy_fail = 0u;
    v->alloc.ready = 0u;             /* 分配器状态表由**重建**时按水印建（见 use_alloc_rebuild） */
    v->alloc.scratch = NULL;
    /* 注：状态表内存（每簇 2 bit）在 `use_alloc_rebuild()` 里按"实际要管的簇数"给，
     * 这里只记容量 —— 只读挂载（probe/ledger/extents/recover）不重建、不占内存。 */

    /*
     * B2 6-α：pack 面（**加性、默认关**）。缓冲容量**必须按本卷几何算**（`--cluster` 变了尺寸就变）：
     * 给少了会被 40 明确拒（"半份 pack"是**静默错数据**——最坏的一种错，故这里先算准）。
     */
    if (g_pack_every > 0u && g_pack_on == 0) {
        fprintf(stderr, "--pack-every 需要 --pack on（否则没有 pack 镜像缓冲）\n");
        return STFS_ERR_INVALID_ARG;
    }
    if (g_pack_every > 0u && g_pack_batch != 0) {
        fprintf(stderr, "--pack-every 与 --pack-batch 互斥（前者满 N 次关闭自动触发；后者显式 pack_batch 命令）\n");
        return STFS_ERR_INVALID_ARG;
    }
    if (g_pack_on != 0) {
        uint64_t pbs = STFS_META_PACK_SPACE_BYTES((uint64_t)v->cluster_size - 8u);

        if (pbs == 0u || pbs > UINT64_C(0xFFFFFFFF)) {
            fprintf(stderr, "--pack：本卷几何的整包空间 %llu B 超出 u32（缓冲给不出）\n",
                    (unsigned long long)pbs);
            return STFS_ERR_INVALID_ARG;
        }
        v->pack_scratch = (uint8_t *)malloc((size_t)pbs);
        if (v->pack_scratch == NULL) {
            fprintf(stderr, "--pack：整包镜像缓冲 %llu B 分配失败\n", (unsigned long long)pbs);
            return STFS_ERR_NO_SPACE;
        }
        memset(v->pack_scratch, 0, (size_t)pbs);
        if (g_pack_batch == 0) {
            v->mctx.pack_scratch = v->pack_scratch;
            v->mctx.pack_scratch_bytes = (uint32_t)pbs;
        }
        /* 阈值（整数毫秒 / 千分比）；**实测值**由 `use_release_cooled()` 每次填。逐字透传 ⇒ 0 或不合法
         * 值不会被工具"纠正"，闸门该报 BADARG 就报（负对照入口）。 */
        v->mctx.cooling_gate = (stfs_meta_cooling_gate_t){0};
        v->mctx.cooling_gate.idle_threshold_ms = g_cool_idle_ms;
        v->mctx.cooling_gate.usage_threshold_permille = g_cool_usage_permille;
        v->mctx.cooling_gate.require_both = (uint8_t)(g_cool_require_both & 0xFFu);
        printf("pack: on  镜像缓冲=%u B（= %u 簇 × payload %u）  冷却闸门阈值: idle_ms=%llu "
               "usage_permille=%llu require_both=%u\n",
               (unsigned)pbs, (unsigned)STFS_META_PACK_CLUSTERS,
               (unsigned)(v->cluster_size - 8u),
               (unsigned long long)g_cool_idle_ms, (unsigned long long)g_cool_usage_permille,
               (unsigned)v->mctx.cooling_gate.require_both);
    }

    /*
     * ★判据②（工具侧档位）：`--io-batch-kb N` 钉住 40 的**批写预算**（样本见 tools/README D9）。
     *
     * 为什么是它而不是 30 的合并开关：`putpat` 一次 1 MiB 的顺序数据写在 40 走
     * `stfs_st_write_clusters_headed`（自带 staging = io_scratch），**从不经 30 的 `stfs_st_write`**
     * ⇒ 只开 `--reqmerge` 时设备写 **52 → 52**（实测）。这里才是"一次设备写覆盖几簇"的闸门：
     * 默认 128 KiB ⇒ 32 簇（= FILE_IO_BATCH_MAX，128 KiB/次，1 MiB 数据 9 次）；显式 0 ⇒ 40 回落到
     * 8 簇（32 KiB/次，1 MiB 数据 33 次 = 改前读数）。128 KiB 与**驱动**既有策略同值
     * （`stfs_win.c` 的 STFS_WIN_IO_BATCH_BYTES），不是新口径；不新增内存 —— staging 仍是既有的
     * `io_scratch`（256 KiB ≥ 32 簇）。
     * 只显式给 `--io-batch-kb N` 时才钉住 putfile 的动态调整；默认值不钉 ⇒ putfile 输出与改前逐字一致。
     */
    if (g_io_batch_kb != 0u) {
        v->mctx.io_batch_bytes = (uint32_t)(g_io_batch_kb * 1024u);
        if (g_io_batch_pin != 0) {
            g_pin_io_batch = 1u;   /* putfile 的速率动态调整不再覆盖它（与 STFS_IO_BATCH_KB 同义） */
        }
    }
    v->mctx.flags = STFS_META_OPEN_INIT_TABLES;
    v->mctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->mctx.storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    v->mctx.storage.safe.device = v->vhandle;
    v->mctx.storage.safe.cluster_size = v->cluster_size;
    /* R3b「解锁」：默认仍是 AC-20.2 的 100 ms ✓（语义不破）；0 = 默认，非 0 = 操作者显式指定。 */
    v->mctx.storage.safe.io_timeout_ms =
        (v->io_timeout_ms != 0u) ? v->io_timeout_ms : (uint32_t)STFS_SAFEPATH_IO_TIMEOUT_MS;
    v->mctx.storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    v->mctx.storage.cluster_scratch = v->st_scratch;
    v->mctx.storage.cluster_scratch_bytes = v->st_scratch_bytes;   /* 事实大小 = 实际分配值 */
    v->mctx.storage.cache_memory = v->bmp_words;
    v->mctx.storage.cache_slots = USE_BMP_SLOTS;
    v->mctx.storage.cache_bytes = (uint32_t)((uint64_t)USE_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->mctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->mctx.storage.geometry.cluster_size = v->cluster_size;
    v->mctx.storage.geometry.segment_count = 0u;   /* 交给包 30 的唯一推导 */
    v->mctx.storage.partition_sectors = v->volume_sectors;
    v->mctx.stage_memory = v->stage;
    v->mctx.stage_bytes = STFS_META_STAGE_BYTES(v->cluster_size - 8u);
    v->mctx.obj_scratch = v->obj_scratch;
    v->mctx.obj_scratch_bytes = STFS_META_OBJ_SCRATCH_BYTES(v->cluster_size - 8u);
    v->mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    v->mctx.host.cookie = v;                  /* 一个 cookie：分配器要问 30 层坏道判据 */
    v->mctx.host.alloc_clusters = use_alloc_clusters;
    v->mctx.host.free_clusters = use_free_clusters;
    v->mctx.host.query_states = use_query_states;
    /* ★task-113（2026-12-16 **删除**）：这里原有三个环境变量旁路 —— STFS_NO_QSTATES /
     *   STFS_NO_OBJ_BATCH / STFS_NO_DIR_CHAIN_CACHE，用来在 A/B 里**私下关掉**库的簇状态回调、
     *   对象批量读、目录链缓存。按 C6 的先例（取证完就撤）删掉，理由三条：
     *     · 全仓零设置点、零文档引用（只在原来那三行出现）⇒ 删掉后默认行为逐字不变；
     *     · 它们改的是**库的行为**，不是工具自己的输出 —— 属最隐蔽那类旁路；
     *     · A/B 结论已经落在 docs/REQMERGE-判据②-2026-12-09.md 与 docs/SCALE-判据③d-2026-12-03.md。
     *   要再测一次就重写三行，但先问一句「这一处需不需要这个多路」（人类 2026-12-14 口径）。 */
    if (getenv("STFS_NO_FILE_BATCH") != NULL) {
        fprintf(stderr, "[obs] 数据块批量读已关（STFS_NO_FILE_BATCH=1 ⇒ 读路径模式 0 逐块）\n");
    }
    if (getenv("STFS_NO_DERIVE_USED") != NULL) {
        stfs_meta_file_derive_used_set(0);
        fprintf(stderr, "[obs] 块头推导已关（STFS_NO_DERIVE_USED=1）\n");
    }
    /* ★2026-12-02（C3 回退证明）：STFS_DIR_ENUM_LEGACY=1 ⇒ 目录枚举退回"每页走整链"。 */
    if (getenv("STFS_DIR_ENUM_LEGACY") != NULL) {
        stfs_meta_dir_enum_set_legacy(1);
        fprintf(stderr, "[obs] 目录枚举已退回旧路径（STFS_DIR_ENUM_LEGACY=1）\n");
    }
    v->mctx.host.now_ns = use_now_ns;
    v->mctx.host.space_used = use_space_used;
    /* ⇑ 五件套；pack 面（B2 6-α）与之**同时**打开：只开收纳不接归还 ⇒ 重建时如实 NOT_SUPPORTED。 */
    v->mctx.host.release_cooled = (g_pack_on != 0) ? use_release_cooled : NULL;
    printf("geometry: cluster=%u  clusters=%llu  payload=%u\n",
           (unsigned)v->cluster_size, (unsigned long long)clusters, (unsigned)(v->cluster_size - 8u));
    return STFS_OK;
}

/* --src-offset: read the SOURCE from byte S (resume must be expressible; R8/P4). */
static uint64_t g_src_offset = 0u;

/* ---------------------------------------------------------------------------
 * B4-①：--snapshot <id> / --subvol <id>
 *
 * 把 `stfs_volume_open_options_t::snapshot` / `::subvol` 真正喂给挂载
 * （在此之前全仓零消费者 ⇒ 快照能建、能列、就是读不回文件）。
 * 语义：视图挂载一律只读（快照是冻结视图）；因此**写命令加这两个参数必然失败**，
 * 这正是"对快照写必拒"的负对照入口。
 * ------------------------------------------------------------------------- */
static stfs_snapshot_id_t g_view_snapshot = 0u;
static stfs_subvol_id_t   g_view_subvol = 0u;
/** snapshot clone 的模式开关（默认 COW = 共享 extent，与"快照不复制数据"同一条语义）。 */
static uint32_t g_clone_full = 0u;
/* ★task-208（判据② 缺口 A）：`--refcount` —— 挂载成功后调 40 的引用计数 attach。
 *   与驱动的 `Parameters\Refcount` 是同一条通道的两种调用方（工具直接调 40 公开入口）。
 *   缓冲 4096 条（= 64 KiB，16 B/条）必须活过整个挂载期（40 的表持有这个指针）。 */
static uint32_t g_refcount_on = 0u;
static union {
    uint64_t align8;
    uint8_t  bytes[4096u * STFS_REFCOUNT_ENTRY_BYTES];
} g_refcount_buf;

/* ---------------------------------------------------------------------------
 * B4-②：回收站参数（--recycle on|off / --recycle-grace <秒>）
 *
 * 三层状态必须分得开，否则"0 = 立即回收"这条裁定会被默认值吞掉：
 *   g_recycle_set == 0 ⇒ 一个参数都没给 ⇒ 用实现侧默认（开启 + 30 天）；
 *   g_recycle_set == 1 ⇒ 显式给值（on/off + 宽限秒数，0 就是立即回收）。
 * ------------------------------------------------------------------------- */
static uint32_t g_recycle_set = 0u;
static uint32_t g_recycle_on = 1u;
static uint64_t g_recycle_grace = 0u;

/* --skip-recovery（2026-12-14）：显式要求挂载**跳过恢复**。
 * 用途：验证库侧"未重放/判据不全"这一态能被表达（`STFS_META_DIRTY_UNKNOWN`）——
 * 跳过恢复之后不许声称干净，这是 `NEEDS_REPLAY` 在库侧唯一诚实的生产者。 */
static uint32_t g_skip_recovery = 0u;

/* --sparse（task-166 交叉迁移）：把写选项的 sparse 置 1（全零块不分配簇、记洞段）。
 * 只作用于 put/putpat/putfile 的写（file_put 与 putfile 循环两处唯一的 wo 构造）；
 * 默认 0 ⇒ 写路径逐字旧行为（全零也照常占簇）。40 的判零粒度 = 块（4 KiB 簇下 4072 B），
 * 所以判据用整块全零的数据（非零模式 putpat 不造洞——如实）。 */
static uint32_t g_sparse = 0u;

static stfs_status_t vol_mount(use_vol_t *v, uint32_t read_only, uint32_t allow_degrade,
                               stfs_volume_info_t *info)
{
    stfs_volume_open_options_t opts;
    uint32_t flags = 0u;
    stfs_status_t rc;
    double t_mount0 = use_now_s();

    if (read_only != 0u) {
        flags |= STFS_MOUNT_READ_ONLY;
    }
    if (allow_degrade != 0u) {
        flags |= STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY;
    }
    if (g_skip_recovery != 0u) {
        flags |= STFS_MOUNT_SKIP_RECOVERY;   /* --skip-recovery：库据此答 UNKNOWN */
    }
    opts = (stfs_volume_open_options_t){0};
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = (v->kind == CARRIER_PHYS) ? "stfs_use(physdisk)" : "stfs_use(image)";
    opts.flags = flags;
    opts.cluster_size = 0u;
    opts.features = 0u;
    opts.snapshot = g_view_snapshot;   /* B4-①：0 = 活动层 */
    opts.subvol = g_view_subvol;       /* B4-①：0 = 默认子卷 */
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    /* 2026-12-03：STFS_READ_NO_VALIDATE=1 时跳过读前整段验证(交付路径自带 CRC 校验)。 */
    /* 2026-12-03：默认走新行为(不重复验证)；STFS_READ_VALIDATE=1 恢复旧的逐块验证。 */
    stfs_meta_read_validate_blocks_set(getenv("STFS_READ_VALIDATE") != NULL ? 1 : 0);
    /* 默认开(新行为)；STFS_READER_SEEK_OFF=1 恢复"每次读从块 0 前进"的旧行为。 */
    stfs_meta_reader_seek_set(getenv("STFS_READER_SEEK_OFF") != NULL ? 0 : 1);
    /* 2026-12-14：读路径两个开关已合并成一个模式（0 逐块 / 1 整段 / 2 自动）。
     *   STFS_READ_MODE 直接选模式；旧的两个环境变量继续认，保证既有取证脚本不用改。 */
    stfs_meta_read_mode_set(getenv("STFS_READ_MODE") != NULL ? atoi(getenv("STFS_READ_MODE"))
                            : (getenv("STFS_READER_BATCH") != NULL ? 1
                               : (getenv("STFS_NO_FILE_BATCH") != NULL ? 0 : 2)));
    rc = stfs_meta_volume_open(&v->mctx, &opts, &v->volume, info);
    if (rc != STFS_OK) {
        /* ★2026-12-02（观测缺口）：早期挂载失败过去是**静默**的——只看到"2 次读后退出"，
         *   连库返回码都没有。任何挂载失败都必须把码与关键入参打出来，否则下一次还是靠猜。 */
        fprintf(stderr,
                "mount 失败：rc=%d (%s) read_only=%u init_tables=%u "
                "stage_bytes=%u obj_scratch_bytes=%u cluster=%u\n",
                (int)rc, rc_name(rc), (unsigned)read_only,
                (unsigned)((opts.flags & STFS_MOUNT_INIT_TABLES) != 0u),
                (unsigned)v->mctx.stage_bytes, (unsigned)v->mctx.obj_scratch_bytes,
                (unsigned)v->cluster_size);
        fprintf(stderr,
                "mount diag: mctx_flags=0x%x flags_effective=0x%x tables_present=%u "
                "tables_created=%u degrade_reason=%u table_bad_kind=%u table_bad_which=%u "
                "subj=%llu+%u snap=%llu+%u sv=%llu+%u txn_id=%llu\n",
                (unsigned)v->mctx.flags, (unsigned)v->mctx.flags_effective,
                (unsigned)v->mctx.status.tables_present,
                (unsigned)v->mctx.status.tables_created,
                (unsigned)v->mctx.status.degrade_reason,
                (unsigned)v->mctx.status.table_bad_kind,
                (unsigned)v->mctx.status.table_bad_which,
                (unsigned long long)v->mctx.ledger.subject_table_cluster,
                (unsigned)v->mctx.ledger.subject_table_clusters,
                (unsigned long long)v->mctx.ledger.snapshot_table_cluster,
                (unsigned)v->mctx.ledger.snapshot_table_clusters,
                (unsigned long long)v->mctx.ledger.subvol_table_cluster,
                (unsigned)v->mctx.ledger.subvol_table_clusters,
                (unsigned long long)v->mctx.ledger.txn_id);
        return rc;
    }
    if (g_refcount_on != 0u) {
        stfs_status_t rrc = stfs_meta_refcount_attach_bytes(
            &v->mctx, (void *)g_refcount_buf.bytes, (uint32_t)sizeof(g_refcount_buf.bytes));

        if (rrc != STFS_OK) {
            fprintf(stderr, "refcount attach 失败：rc=%d (%s)\n", (int)rrc, rc_name(rrc));
            {
                stfs_status_t vrc_rc = stfs_meta_volume_close(v->volume);
                if (vrc_rc != STFS_OK) {
                    fprintf(stderr, "volume close 失败 rc=%d ⇒ 本命令按失败处理\n", (int)vrc_rc);
                    g_vol_close_fail = 1u;
                }
            }
            v->volume = STFS_HANDLE_INVALID;
            return rrc;
        }
    }
    if (rc == STFS_OK) {
        v->mounted = 1;
        /*
         * B4-①：`mounted_ro` 必须是**生效值**，不是"请求值"。
         * 视图挂载（`--snapshot/--subvol`）由实现侧强制只读 ⇒ 只按入参记
         * 会让 file_open_exist() 继续申请 READ|WRITE，然后被自己的写闸门挡成
         * `-61 READ_ONLY`（实测：`get --snapshot N` 一条都读不回来）。
         */
        v->mounted_ro = ((read_only != 0u || v->mctx.read_only != 0u) ? 1u : 0u);
        /*
         * 上限**如实可见**：主体表能装多少行只由"调用方给的行内存"决定（裁定 §1 ②）。
         * 每次都把生效值打出来——否则 `NO_SPACE` 会被误读成"实现里有固定上限"。
         */
        {
            const stfs_meta_subject_table_t *stt = stfs_meta_subject_table_of(v->volume);
            const stfs_meta_subject_chain_t *stc = stfs_meta_subject_chain_of(v->volume);

            printf("subject: rows_capacity=%u index_slots=%u\n",
                   (unsigned)((stt != NULL) ? stt->rows_capacity : 0u),
                   (unsigned)((stc != NULL) ? stc->slots_capacity : 0u));
        }
        if (g_recycle_set != 0u) {
            stfs_meta_recycle_config_t rcfg;

            memset(&rcfg, 0, sizeof(rcfg));
            rcfg.struct_size = (uint32_t)sizeof(rcfg);
            rcfg.enabled = (g_recycle_on != 0u) ? 1u : 0u;
            rcfg.grace_seconds = g_recycle_grace;
            (void)stfs_meta_recycle_configure(&v->mctx, &rcfg);
            printf("recycle: enabled=%u grace_seconds=%llu\n", (unsigned)rcfg.enabled,
                   (unsigned long long)rcfg.grace_seconds);
        }
        if (g_pack_every > 0u && read_only == 0u && v->mctx.read_only == 0u) {
            stfs_status_t prc = stfs_meta_pack_batch_config(v->volume, g_pack_every);

            if (prc != STFS_OK) {
                fprintf(stderr, "pack_batch_auto: 配置失败 rc=%d (%s)\n", (int)prc, rc_name(prc));
                {
                    stfs_status_t crc = stfs_meta_volume_close(v->volume);

                    if (crc != STFS_OK) {
                        fprintf(stderr, "volume close(收尾提交) 失败 rc=%d（原错误 rc=%d）\n",
                                (int)crc, (int)prc);
                        g_vol_close_fail = 1u;
                    }
                }
                v->volume = STFS_HANDLE_INVALID;
                v->mounted = 0;
                return prc;
            }
            printf("pack_batch_auto: every=%u（写后批量收纳触发面；默认 0=关）\n",
                   (unsigned)g_pack_every);
        }
        if (v->mctx.view_snapshot != 0u || v->mctx.view_subvol != 0u) {
            printf("view: snapshot=%llu subvol=%llu read_only=%u  （读面已切到%s视图）\n",
                   (unsigned long long)v->mctx.view_snapshot,
                   (unsigned long long)v->mctx.view_subvol,
                   (unsigned)v->mctx.read_only,
                   (v->mctx.view_snapshot != 0u) ? "快照" : "子卷");
        }
        /* R-b：显式要求接线时**读写挂载后**立刻挂上（失败 ⇒ fail closed，不静默裸奔） */
        if (read_only == 0u && g_wire_on != 0u) {
            stfs_status_t wrc = wire_attach(v);

            if (wrc != STFS_OK) {
                fprintf(stderr, "journal_wire: 接线失败 rc=%d (%s) ⇒ 拒绝在不接线状态下继续\n",
                        (int)wrc, rc_name(wrc));
                {
            stfs_status_t vrc2 = stfs_meta_volume_close(v->volume);
            if (vrc2 != STFS_OK) {
                fprintf(stderr, "volume close 失败 rc=%d ⇒ 本命令按失败处理\n", (int)vrc2);
                g_vol_close_fail = 1u;
            }
        }
                v->mounted = 0;
                return wrc;
            }
        }
        unwritten_dump(v, "mount");
    }
    if (rc == STFS_OK) {
        printf("mount_s=%.3f（只含挂载本身；坏簇扫描默认关闭，需要时 --deep-scan）\n",
               use_now_s() - t_mount0);
    }
    return rc;
}

/**
 * 水印 = 1 + max(保留区末端, 元数据表末端, 主体表里每个在用对象末端)。
 *
 * 必须"先只读挂载、再抬分配器、最后读写挂载"，否则 `STFS_META_OPEN_INIT_TABLES`
 * 会在读水印**之前**就按簇 1 起分配，把总账自述的保留区与既有对象覆盖掉。
 */
static void vol_watermark(use_vol_t *v, uint64_t *out_wm, char *why, size_t why_n)
{
    const stfs_meta_context_t *c = &v->mctx;
    const stfs_meta_snapshot_table_t *snt = stfs_meta_snapshot_table_of(v->volume);
    const stfs_meta_subvol_table_t *svt = stfs_meta_subvol_table_of(v->volume);
    const stfs_meta_subject_table_t *stt = stfs_meta_subject_table_of(v->volume);
    const stfs_meta_subject_chain_t *sct = stfs_meta_subject_chain_of(v->volume);
    uint64_t wm = 1u;
    uint32_t i;
    uint64_t cand;

    cand = (uint64_t)c->ledger.checkpoint_cluster + 1u;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.root_log_cluster + 1u;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.crossfile_start_cluster + (uint64_t)c->ledger.crossfile_clusters;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.subject_table_cluster + (uint64_t)c->ledger.subject_table_clusters;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.snapshot_table_cluster + (uint64_t)c->ledger.snapshot_table_clusters;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.subvol_table_cluster + (uint64_t)c->ledger.subvol_table_clusters;
    if (cand > wm) { wm = cand; }
    /*
     * ★ B4-① 实测缺陷（2026-10-24）：**快照/子卷条目各自的冻结根**必须计入水印。
     *
     * 为什么必须：快照创建**不复制数据**，条目里的 root_cluster 就是"快照时刻的主体表"，
     * 它此后仍被快照引用（CoW 承诺旧簇对它一直有效）。水印漏掉它 ⇒ 分配器会把这个
     * 仍被引用的簇再发出去 ⇒ 下一次写入把**快照的元数据原地覆盖**，症状是
     * "get --snapshot N 读到的是当前版本"（本脚本第一次跑就是这么红的），
     * 而 40 层的 bump 分配器从 1 起顺序发、恰好没踩到，所以包内用例是绿的。
     */
    for (i = 0u; snt != NULL && i < snt->head.count; i++) {
        const stfs_meta_snapshot_entry_t *snap = &snt->entries[i];

        if (snap->active == 0u || snap->root_clusters == 0u) {
            continue;
        }
        cand = (uint64_t)snap->root_cluster + (uint64_t)snap->root_clusters;
        if (cand > wm) { wm = cand; }
    }
    for (i = 0u; svt != NULL && i < svt->head.count; i++) {
        const stfs_meta_subvol_entry_t *sv = &svt->entries[i];

        if (sv->active == 0u || sv->root_clusters == 0u) {
            continue;
        }
        cand = (uint64_t)sv->root_cluster + (uint64_t)sv->root_clusters;
        if (cand > wm) { wm = cand; }
    }
    /* 主体表里**每个在用对象**（含上一次会话建的文件/目录对象）。
     * C-46：行镜像已外置，行数由镜像头给出（不再有"容量 = 4096"的格式常量）。 */
    for (i = 0u; stt != NULL && i < stt->head.count; i++) {
        const stfs_meta_subject_entry_t *e = &stt->entries[i];
        cand = (uint64_t)e->obj_cluster + (uint64_t)e->obj_clusters;
        if (e->obj_clusters != 0u && cand > wm) { wm = cand; }
        cand = (uint64_t)e->dst_cluster + (uint64_t)e->dst_clusters;
        if (e->dst_clusters != 0u && cand > wm) { wm = cand; }
    }
    /*
     * C-46：主体表的**数据分片**是各自独立的对象，**行镜像里看不到它们**——总账只指向
     * 根索引，分片首簇记在根索引载荷里（`stfs_meta_subject_chain_load` 已把它们拷进
     * `subject_chain.slots[s].cluster`）。水印 = "全部在用对象" 就必须把它们算进来：
     * 漏掉它们，分配器下一会话就会把**仍在用的分片簇**发出去（历史实测 2026-09-30、**当时每片 33 行**：
     * 写满 4 条目录项后 `watermark: next=41` 恰等于分片 0 的簇号；**B8 复算后每片 31 行**，
     * 跨片点 = 第 **32** 个主体），后果是——
     *   ① 首片装满（**31 行** = ((4088 − 72) − 48) ÷ 128）后其**内容不再变化 ⇒ 不再是脏片 ⇒ 永不重写**，
     *      被复用掉的簇没有任何后续提交会救回来 ⇒ 重挂载 `chain_load` 读到别的对象 ⇒
     *      `CORRUPT`（目录项丢失 / `ls` 变 0 条）；
     *   ② 未满时虽然每次提交都重写分片，但同一会话内被覆盖的旧像会让
     *      "分片 → 新簇"的映射与盘上字节错位。
     * 分片是**1 簇对象**（`subject_chain.slots[s]`），故末端为 `cluster + 1`。
     */
    for (i = 0u; sct != NULL && i < sct->shard_count; i++) {
        uint32_t sc = sct->slots[i].cluster;

        if (sc != 0u) {
            cand = (uint64_t)sc + 1u;
            if (cand > wm) { wm = cand; }
        }
    }
    if (wm > (uint64_t)v->alloc.nclusters) {
        wm = (uint64_t)v->alloc.nclusters;  /* 不越卷；越界由 40/30 如实报错 */
    }
    *out_wm = wm;
    if (why != NULL && why_n > 0u) {
        (void)snprintf(why, why_n,
                       "reserved[chk=%u rootlog=%u xf=%u+%u] tables[sub=%u+%u snap=%u+%u sv=%u+%u] tables_present=%u",
                       (unsigned)c->ledger.checkpoint_cluster, (unsigned)c->ledger.root_log_cluster,
                       (unsigned)c->ledger.crossfile_start_cluster,
                       (unsigned)c->ledger.crossfile_clusters,
                       (unsigned)c->ledger.subject_table_cluster,
                       (unsigned)c->ledger.subject_table_clusters,
                       (unsigned)c->ledger.snapshot_table_cluster,
                       (unsigned)c->ledger.snapshot_table_clusters,
                       (unsigned)c->ledger.subvol_table_cluster,
                       (unsigned)c->ledger.subvol_table_clusters,
                       (unsigned)c->tables_present);
    }
}

/** 只读挂载一次算水印，然后关掉（**零写**），再读写挂载。 */
/** 统一出口：所有命令必须经它返回（close 失败 ⇒ 写命令翻红）。 */
static int use_exit(use_vol_t *v, int ret)
{
    const stfs_meta_stats_t *mst = stfs_meta_stats(v->volume);
    static const stfs_meta_stats_t mst_zero;

    if (mst == NULL) {
        mst = &mst_zero;
    }
    /* ★2026-12-02：把 io-count 收到**唯一出口**，并且**在 vol_release 之前**打。
     *   两个理由：① 原来只有只读分支打，写命令（putpat/create/putfile）没有读数，
     *   而判据②真正缺的就是写侧的数；② 放在 release 之后会把"关卷/收尾提交"的 I/O
     *   算进本次操作，读数和命令不对应。 */
#ifdef STFS_DBG_IO_BANDS
    { extern unsigned long long g_stfs_dbg_rr_calls, g_stfs_dbg_rr_bytes;
      extern unsigned long long g_stfs_dbg_rc_calls, g_stfs_dbg_rc_clusters;
      { extern unsigned long long g_stfs_dbg_win[64][4]; extern unsigned int g_stfs_dbg_win_n; unsigned int _w;
        fprintf(stderr, "[RDWIN2] n=%u:", g_stfs_dbg_win_n);
        for (_w = 0; _w < g_stfs_dbg_win_n; _w++) fprintf(stderr, " (%llu,%llu+%llu)", g_stfs_dbg_win[_w][0], g_stfs_dbg_win[_w][1], g_stfs_dbg_win[_w][2]);
        fprintf(stderr, "\n"); }
      extern unsigned long long g_stfs_dbg_rr_win, g_stfs_dbg_rr_fb;
      extern unsigned long long g_stfs_dbg_fr_calls, g_stfs_dbg_fr_bytes;
      fprintf(stderr, "[RDFR] file_read_calls=%llu file_read_bytes=%llu\n", g_stfs_dbg_fr_calls, g_stfs_dbg_fr_bytes);
      fprintf(stderr, "[RDEXIT] window_hit=%llu fallback=%llu\n", g_stfs_dbg_rr_win, g_stfs_dbg_rr_fb);
      { extern unsigned long long g_stfs_dbg_cow_rcl, g_stfs_dbg_f48_rcl, g_stfs_dbg_f50_rcl;
        { extern unsigned long long g_stfs_dbg_fx_rcl;
          fprintf(stderr, "[RDSITE] cow=%llu fx=%llu\n", g_stfs_dbg_cow_rcl, g_stfs_dbg_fx_rcl); } }
      fprintf(stderr, "[RDRR] reader_calls=%llu reader_bytes=%llu rc_calls=%llu rc_clusters=%llu\n",
              g_stfs_dbg_rr_calls, g_stfs_dbg_rr_bytes, g_stfs_dbg_rc_calls, g_stfs_dbg_rc_clusters); }
#endif
    { extern unsigned long long g_stfs_dbg_wb_map, g_stfs_dbg_wb_commit;
      /* 站点桶尺寸取 30 层的 `STFS_ST_WB_SITE_COUNT`（storage.h），不再写死 8：
       * 原来自写 `[8]` 且不带站点宏 ⇒ 30 若加第 9 个站点，本工具仍按 8 读 ⇒ **静默漏一桶**
       * （不越界、也不报错，只是永久少一笔账）。数组的 extern 声明也改由 storage.h 给出，
       * 本层不再抄第二份。 */
      static const char *const site_name[] = {
          "range_repair", "cluster_span", "cluster_headed", "cluster_init",
          "run_headed", "slot_persist", "bitmap_header", "repair_write",
          "site_less" };   /* ★2026-12-11（Lead）：加 SITE_LESS 兜底桶时漏了这里，静态断言当场报错——
                            *   这正是它存在的意义：宁可编译红，也不要少读一个桶。 */
      /* 编译期断言：名字表长度 == 站点数。30 加站点时这里先红，逼着补上名字，
       * 而不是"少读一个桶、谁也不知道"。 */
      STFS_STATIC_ASSERT(sizeof(site_name) / sizeof(site_name[0]) == STFS_ST_WB_SITE_COUNT,
                         "写站点名字表必须与 STFS_ST_WB_SITE_COUNT 等长");
      unsigned i;
      fprintf(stderr, "[WRACC] map_bytes=%llu commit_bytes=%llu\n",
              g_stfs_dbg_wb_map, g_stfs_dbg_wb_commit);
      for (i = 0; i < STFS_ST_WB_SITE_COUNT; i++) {
          if (g_stfs_st_wb_site_calls[i] == 0ull && g_stfs_st_wb_site_bytes[i] == 0ull) continue;
          fprintf(stderr, "[WBSITE] %-15s calls=%llu bytes=%llu\n", site_name[i],
                  g_stfs_st_wb_site_calls[i], g_stfs_st_wb_site_bytes[i]);
      } }
#ifdef STFS_DBG_LBATRACE
    { extern int stfs_st_dbg_lba_n, stfs_st_dbg_lba_cnt[];
      extern unsigned long long stfs_st_dbg_lba[];
      extern unsigned stfs_st_dbg_lba_site[], stfs_st_dbg_lba_site2[];
      int _i;
      for (_i = 0; _i < stfs_st_dbg_lba_n; _i++) {
          fprintf(stderr, "[WLBA] seq=%d lba=%llu x%d site=%u site2=%u\n", _i,
                  stfs_st_dbg_lba[_i], stfs_st_dbg_lba_cnt[_i],
                  stfs_st_dbg_lba_site[_i],
                  stfs_st_dbg_lba_site2[_i] == 0xFFFFFFFFu ? 999u : stfs_st_dbg_lba_site2[_i]);
      }
      { extern unsigned long long g_stfs_st_wtr_lba[];
        extern unsigned int g_stfs_st_wtr_sec[], g_stfs_st_wtr_site[], g_stfs_st_wtr_src[], g_stfs_st_wtr_n;
        unsigned _k;
        for (_k = 0u; _k < g_stfs_st_wtr_n; _k++) {
            static const char *const srcn[] = { "direct", "window", "BEGIN", "END" };
            unsigned _s = g_stfs_st_wtr_src[_k];

            fprintf(stderr, "[WTR] %u %s lba=%llu sec=%u site=%u\n", _k,
                    (_s < 4u) ? srcn[_s] : "?",
                    g_stfs_st_wtr_lba[_k], g_stfs_st_wtr_sec[_k], g_stfs_st_wtr_site[_k]);
        } } }
#endif
    if (g_wcwin != 0) {
        extern unsigned long long g_stfs_st_wcwin_buffered, g_stfs_st_wcwin_flushed, g_stfs_st_wcwin_runs;
        extern unsigned long long g_stfs_st_wcwin_begin_calls, g_stfs_st_wcwin_begin_ok;
        extern unsigned long long g_stfs_st_wcwin_rej[];
        printf("wcwin-count: buffered=%llu flushed=%llu merged_runs=%llu begin=%llu/%llu"
               " rej=[slot0=%llu partial=%llu unaligned=%llu overlap=%llu dup=%llu full=%llu]\n",
               g_stfs_st_wcwin_buffered, g_stfs_st_wcwin_flushed, g_stfs_st_wcwin_runs,
               g_stfs_st_wcwin_begin_ok, g_stfs_st_wcwin_begin_calls,
               g_stfs_st_wcwin_rej[0], g_stfs_st_wcwin_rej[1], g_stfs_st_wcwin_rej[2],
               g_stfs_st_wcwin_rej[3], g_stfs_st_wcwin_rej[4], g_stfs_st_wcwin_rej[5]);
    }
    printf("io-count: writes=%llu write_bytes=%llu reads=%llu read_bytes=%llu objs_read=%llu\n",
           (unsigned long long)v->mctx.storage.io_write_calls,
           (unsigned long long)v->mctx.storage.io_write_bytes,
           (unsigned long long)v->mctx.storage.io_read_calls,
           (unsigned long long)v->mctx.storage.io_read_bytes,
           (unsigned long long)mst->objects_read);
    /* ★判据② 读数（2026-12-09）：**单次设备请求的最大字节**。
     * 为什么需要它：判据② 是"请求粒度 ≥64 KiB"，而 io-count 只给次数与总字节 ——
     * 52 次 × 平均 21 KiB 与 28 次 × 平均 40 KiB 都能满足"总数"，只有 max 能证明单次粒度。
     * 只在 STFS_DEBUG_IO 打开时打印（默认输出逐字不变；守卫包装器也是这时才装）。 */
    if (g_dbg_io != 0) {
        printf("io-max: write=%llu B read=%llu B（STFS_DEBUG_IO；单次设备请求的最大字节）\n",
               (unsigned long long)g_dbg_wmax, (unsigned long long)g_dbg_rmax);
    }
    printf("file-io: batch_reads=%llu hdr_skipped=%llu\n",
           (unsigned long long)mst->file_batch_reads,
           (unsigned long long)mst->block_hdr_skipped);
    printf("dir-walk: manifest_calls=%llu chunk_loads=%llu cache_hits=%llu\n",
           (unsigned long long)mst->dir_manifest_calls,
           (unsigned long long)mst->dir_chunk_loads,
           (unsigned long long)mst->dir_chain_cache_hits);
    /* ★2026-12-03：目录名/属性两条内存索引的计数（纯观测，不改任何判定）。
     * 为什么单独一行：dir-walk 那行是"走了多少链"，这行是"省掉了多少链"——两者相除
     * 才是索引的真实命中率；混在一起就又一次变成"把两笔账加在一起"。 */
    /* ★2026-12-03（读数纪律）：块装载**按调用点分桶**。名字与顺序都取自
     * meta.h 的 STFS_META_DIR_LOAD_SITE_LIST（单一事实源），不在这里另写一份。
     * 为什么要它：一个总数 + 一句"大头是 X"的推测，同一天里连续四次归错
     * （PERF §9.3/§19.4/§30.2）；分桶之后"剩下的那 38 块是谁"是可判读的事实。 */
    {
        static const char *const site_names[] = {
#define STFS_SITE_NAME(name) #name,
            STFS_META_DIR_LOAD_SITE_LIST(STFS_SITE_NAME)
#undef STFS_SITE_NAME
        };
        unsigned k;
        unsigned nsites = (unsigned)(sizeof(site_names) / sizeof(site_names[0]));

        if (nsites > (unsigned)STFS_META_DIR_LOAD_SITES) {
            nsites = (unsigned)STFS_META_DIR_LOAD_SITES;
        }
        printf("dir-site:");
        for (k = 0u; k < nsites; k++) {
            if (mst->dir_chunk_loads_by_site[k] != 0ull) {
                printf(" %s=%llu", site_names[k],
                       (unsigned long long)mst->dir_chunk_loads_by_site[k]);
            }
        }
        printf("\n");
    }
    printf("dir-idx: builds=%llu hits=%llu misses=%llu mismatch=%llu"
           " | subj hits=%llu misses=%llu mismatch=%llu | shadow bad=%llu/%llu\n",
           (unsigned long long)mst->dir_idx_builds,
           (unsigned long long)mst->dir_idx_hits,
           (unsigned long long)mst->dir_idx_misses,
           (unsigned long long)mst->dir_idx_mismatch,
           (unsigned long long)mst->dir_subj_hits,
           (unsigned long long)mst->dir_subj_misses,
           (unsigned long long)mst->dir_subj_mismatch,
           (unsigned long long)mst->dir_idx_shadow_bad,
           (unsigned long long)mst->dir_idx_shadow_checks);
    {
        unsigned k;
        printf("obj-by-kind:");
        for (k = 0u; k < 16u; k++) {
            if (mst->obj_loads_by_kind[k] != 0ull) {
                printf(" kind%u=%llu", k, (unsigned long long)mst->obj_loads_by_kind[k]);
            }
        }
        printf("\n");
    }
    vol_release(v);
    if (ret == 0 && (g_close_fail != 0u || g_vol_close_fail != 0u)) {
        fprintf(stderr, "收尾提交失败（file/volume/device close）⇒ 本命令按失败返回\n");
        ret = 1;
    }
    return ret;
}

static stfs_status_t vol_mount_rw_safe(use_vol_t *v, stfs_volume_info_t *info)
{
    stfs_volume_info_t roinfo;
    uint64_t wm = 1u;
    char why[256];
    stfs_status_t rc;
    double t_rw0 = use_now_s();   /* ★语义：覆盖 RO 挂载 + 分配器重建(含 bad-check) + RW 挂载 */

    memset(why, 0, sizeof(why));
    rc = vol_mount(v, 1u, 1u, &roinfo);
    if (rc != STFS_OK) {
        fprintf(stderr, "只读预挂载失败（rc=%d %s）：无法安全推导分配水印，拒绝写入。\n",
                (int)rc, rc_name(rc));
        return rc;
    }
    vol_watermark(v, &wm, why, sizeof(why));
    printf("watermark: next=%llu  (%s)\n", (unsigned long long)wm, why);
    /*
     * ★ 批 70-F：**在这个只读窗口内**按盘上真相重建包 70 的分配器（30 层句柄此刻
     * 仍活着 ⇒ `seal` 的坏道先验否决问得到真判据）。重建失败 ⇒ 拒绝写入（如实红）。
     */
    if (use_alloc_rebuild(v, wm) != 0) {
        {
            stfs_status_t vrc2 = stfs_meta_volume_close(v->volume);
            if (vrc2 != STFS_OK) {
                fprintf(stderr, "volume close 失败 rc=%d ⇒ 本命令按失败处理\n", (int)vrc2);
                g_vol_close_fail = 1u;
            }
        }
        v->mounted = 0;
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_volume_close(v->volume);
    v->mounted = 0;
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * ★ 必须清掉只读标志：`stfs_meta_volume_open()` 在只读挂载时会把
     * `STFS_ST_OPEN_READ_ONLY` 写进 `ctx->storage.flags`，而 `stfs_meta_volume_close()`
     * **不回收**它。不清的话第二次挂载会被判成只读（`read_only = opts->flags 或
     * storage.flags`）⇒ `INIT_TABLES` 不生效、表建不出来、所有写入一律被拒
     * （本轮实测：`mkdir` 返回 -61，根因就在这里）。
     */
    v->mctx.storage.flags &= ~(uint32_t)STFS_ST_OPEN_READ_ONLY;
    rc = vol_mount(v, 0u, 1u, info);
    if (rc != STFS_OK) {
        fprintf(stderr, "读写挂载失败（rc=%d %s）\n", (int)rc, rc_name(rc));
        return rc;
    }
    printf("alloc:   包 70 有状态分配器已接线（nclusters=%llu 记账=**盘上逐区间真相**；"
           "诊断水印=%llu；连续优先 + next-fit，free **真的回收**）\n",
           (unsigned long long)v->alloc.nclusters, (unsigned long long)v->alloc.wm);
    /* 可写窗口里补一次坏道复判（判据完整）⇒ 真实坏簇经 hold 标回已用。 */
    use_alloc_bad_recheck(v);
    printf("rw_mount_total_s=%.3f（RO 挂载 + 分配器重建 + bad-check + RW 挂载；不再漏掉全卷遍历）\n",
           use_now_s() - t_rw0);
    return STFS_OK;
}

/* ---------------------------------------------------------------- 目录/文件查找 */

/**
 * 长度感知的名字比较（ASCII 大小写折叠）。
 *
 * ⚠️ 为什么不能直接用 40 的 `stfs_meta_name_fold_eq`：它是**NUL 终止**比较，而
 * `stfs_dir_entry_t::name` 按 40 的函数头注释是**借用指针**，指向目录块载荷里的名字字节
 * （盘上格式："其后为名字字节（UTF-8，**无 NUL**）"），载荷只做 **4 字节对齐填充**
 * （`names.c` 编码：`(16 + name_len + 3) & ~3`，填充字节显式归零）。
 * 于是当 `name_len % 4 == 0`（恰好没有填充字节）**且**其后紧跟另一条有效记录时，
 * 比较会一路读进下一条记录头 ⇒ 该条目"查不到"，而 `ls` 按 `name_len` 打印照常显示它。
 *
 * 本轮实测（工具侧查名缺陷，独立于活①②③）：同一目录内 `keep`(4)/`aaaa`(4) **查不到**，
 * `bbbbb`(5)/`cccccc`(6)/`ddddddd`(7)/`ee`(2) 正常，块内最后一条 `ffff`(4) 也正常
 * （其后是零填充的块尾）。即：判据就是"`name_len % 4 == 0` 且不是块内最后一条"。
 */
static uint32_t use_name_eq(const stfs_dir_entry_t *e, const char *name)
{
    uint32_t i;
    size_t n;

    if (e == NULL || name == NULL || e->name == NULL) {
        return 0u;
    }
    n = strlen(name);
    if (n != (size_t)e->name_len) {
        return 0u;                        /* 长度不同即不等 ⇒ 绝不越界读 */
    }
    for (i = 0u; i < e->name_len; i++) {
        unsigned char ca = (unsigned char)e->name[i];
        unsigned char cb = (unsigned char)name[i];
        if (ca >= (unsigned char)'A' && ca <= (unsigned char)'Z') {
            ca = (unsigned char)(ca - (unsigned char)'A' + (unsigned char)'a');
        }
        if (cb >= (unsigned char)'A' && cb <= (unsigned char)'Z') {
            cb = (unsigned char)(cb - (unsigned char)'A' + (unsigned char)'a');
        }
        if (ca != cb) {
            return 0u;
        }
    }
    return 1u;
}

/** 在 `parent` 目录里按名查找（长度感知折叠比较）。`out_name` 拷贝到调用方缓冲。 */
static stfs_status_t dir_find(use_vol_t *v, stfs_handle_t parent, const char *name,
                              stfs_dir_entry_t *out, char *namebuf, uint32_t namebuf_cap)
{
    stfs_dir_enum_options_t eo;
    stfs_dir_enum_result_t  er;
    stfs_cursor_t cur;
    stfs_dir_entry_t *ents;
    stfs_status_t rc = STFS_ERR_NOT_FOUND;
    uint32_t guard = 0u;

    ents = (stfs_dir_entry_t *)malloc(sizeof(stfs_dir_entry_t) * USE_ENUM_MAX);
    if (ents == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    memset(&cur, 0, sizeof(cur));
    for (guard = 0u; guard < USE_ENUM_PAGES; guard++) {
        uint32_t i;
        memset(ents, 0, sizeof(stfs_dir_entry_t) * USE_ENUM_MAX);
        memset(&er, 0, sizeof(er));
        er.struct_size = (uint32_t)sizeof(er);
        er.entries = ents;
        memset(&eo, 0, sizeof(eo));
        eo.struct_size = (uint32_t)sizeof(eo);
        eo.handle = parent;
        eo.max_entries = USE_ENUM_MAX;
        eo.want_subjects = 1u;
        eo.cursor = (guard == 0u) ? NULL : &cur;
        rc = stfs_meta_dir_enum(v->volume, &eo, &er);
        if (rc == STFS_ERR_NOT_FOUND) {
            rc = STFS_ERR_NOT_FOUND;
            break;
        }
        if (rc != STFS_OK) {
            break;
        }
        for (i = 0u; i < er.entry_count; i++) {
            if (use_name_eq(&ents[i], name) != 0u) {
                *out = ents[i];
                out->name = NULL;
                if (namebuf != NULL && namebuf_cap > 0u) {
                    uint32_t n = ents[i].name_len;
                    if (n >= namebuf_cap) { n = namebuf_cap - 1u; }
                    memcpy(namebuf, ents[i].name, n);
                    namebuf[n] = '\0';
                }
                rc = STFS_OK;
                goto done;
            }
        }
        if (er.cursor.more == 0u) {
            rc = STFS_ERR_NOT_FOUND;
            break;
        }
        cur = er.cursor;
    }
done:
    free(ents);
    return rc;
}

static stfs_status_t dir_open_child(use_vol_t *v, const stfs_subject_t *subj,
                                    stfs_handle_t *out)
{
    stfs_meta_handle_slot_t *s = stfs_meta_slot_alloc(v->volume, STFS_META_SLOT_DIR, subj, 0u);
    if (s == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    *out = (stfs_handle_t)(uintptr_t)s;
    return STFS_OK;
}

/**
 * 路径解析：`/a/b/c` → 父目录句柄 + 末分量 `c`。
 * 40 的 `file_open` **只接受单分量**（多分量路径解析"留后续批次"），故本工具自己走。
 * 逐级 `dir_enum` 定位 + 为中间目录各分配一个 DIR 句柄（句柄槽上限 64）。
 */
/* 回收 `path_resolve()` 记下的目录句柄（卷句柄不是目录句柄，必须排除）。 */
static void use_release_dirs(use_vol_t *v)
{
    uint32_t i;

    for (i = 0u; i < v->opened_dir_n; i++) {
        stfs_handle_t h = v->opened_dirs[i];
        if (h != STFS_HANDLE_INVALID && h != v->volume) {
            (void)stfs_meta_dir_close(v->volume, h);
        }
    }
    v->opened_dir_n = 0u;
}

static stfs_status_t path_resolve(use_vol_t *v, const char *path,
                                 stfs_handle_t *out_parent, char *out_leaf, uint32_t leaf_cap)
{
    char buf[512];
    char *p, *seg;
    stfs_handle_t parent;
    size_t n;

    if (path == NULL || out_parent == NULL || out_leaf == NULL || leaf_cap == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    n = strlen(path);
    if (n == 0u || n >= sizeof(buf)) {
        return STFS_ERR_INVALID_ARG;
    }
    memcpy(buf, path, n + 1u);
    /* 去掉结尾 '/'（"/d/" ≡ "/d"） */
    while (n > 1u && buf[n - 1u] == '/') {
        buf[n - 1u] = '\0';
        n--;
    }
    parent = v->volume;                 /* 约定：**卷句柄即根目录句柄** */
    seg = buf;
    while (*seg == '/') {
        seg++;
    }
    if (*seg == '\0') {
        return STFS_ERR_INVALID_ARG;    /* 路径指向根：本工具不做"删根/读根"动作 */
    }
    for (;;) {
        char *slash = strchr(seg, '/');
        if (slash == NULL) {
            if (strlen(seg) >= (size_t)leaf_cap) {
                return STFS_ERR_NAME_INVALID;
            }
            memcpy(out_leaf, seg, strlen(seg) + 1u);
            *out_parent = parent;
            return STFS_OK;
        }
        *slash = '\0';
        {
            stfs_dir_entry_t e;
            stfs_handle_t child;
            stfs_status_t rc;
            memset(&e, 0, sizeof(e));
            rc = dir_find(v, parent, seg, &e, NULL, 0u);
            if (rc != STFS_OK) {
                return rc;
            }
            if (e.class_ != 1u) {
                return STFS_ERR_NOT_DIR;
            }
            rc = dir_open_child(v, &e.subject, &child);
            if (rc != STFS_OK) {
                return rc;
            }
            /* 记账（不在这里回收：本函数返回的父句柄调用方还要用） */
            if (v->opened_dir_n < (uint32_t)(sizeof(v->opened_dirs) / sizeof(v->opened_dirs[0]))) {
                v->opened_dirs[v->opened_dir_n++] = child;
            }
            parent = child;
        }
        p = slash + 1;
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            return STFS_ERR_NAME_INVALID;
        }
        seg = p;
    }
}

static stfs_status_t file_open_exist(use_vol_t *v, stfs_handle_t parent, const char *leaf,
                                    stfs_handle_t *out_handle, stfs_file_attrs_t *out_attrs)
{
    stfs_file_open_options_t fo;
    uint32_t created = 0u;

    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = parent;
    fo.component = leaf;
    fo.flags = 0u;
    /*
     * ★ R8「实现不绕路」（P4）：**按卷能给的权限如实申请**，不做"先试 READ|WRITE、失败再退 READ"的旁路 ✗。
     *   卷是只读挂载（`v->mounted_ro != 0`）⇒ 只申请 READ（纯读子命令 get/stat/extents 因此可用 ✓）；
     *   卷可写 ⇒ 申请 READ|WRITE（写命令照旧 ✓）。写命令若在只读卷上写，随后的写调用会**如实失败** ✓。
     */
    fo.access = (v->mounted_ro != 0u) ? (uint64_t)STFS_ACCESS_READ
                                      : ((uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE);
    return stfs_meta_file_open(v->volume, &fo, out_handle, out_attrs, &created);
}

/* ---------------------------------------------------------------- 子命令 */

static int cmd_probe(use_vol_t *v)
{
    stfs_volume_info_t info;
    stfs_status_t rc;

    printf("=== probe（**零写**）===\n");
    if (v->kind == CARRIER_PHYS) {
        /* 物理盘：只读核身已由 carrier_open_phys 完成；此处**不再打开**写句柄。 */
        printf("phys_identify: 只读核身完成（本子命令不调用 stfs_phys_open、不打魔数）\n");
    }
    rc = vol_mount(v, 1u, 1u, &info);
    rc_print("mount(read-only)", rc);
    if (rc != STFS_OK) {
        return 1;
    }
    printf("volume: abi=%u.%u cluster=%u label=\"%s\" total_bytes=%llu free_bytes=%llu\n",
           (unsigned)info.abi_major, (unsigned)info.abi_minor, (unsigned)info.cluster_size,
           info.label, (unsigned long long)info.total_bytes,
           (unsigned long long)info.free_bytes);
    printf("volume: vol_attrs=0x%llX format_disk=%u format_meta=%u tables_present=%u\n",
           (unsigned long long)info.vol_attrs, (unsigned)info.format_version_disk,
           (unsigned)info.format_version_meta, (unsigned)v->mctx.tables_present);
    printf("journal: root_log_cluster=%u checkpoint_cluster=%u crossfile=%u+%u\n",
           (unsigned)v->mctx.ledger.root_log_cluster,
           (unsigned)v->mctx.ledger.checkpoint_cluster,
           (unsigned)v->mctx.ledger.crossfile_start_cluster,
           (unsigned)v->mctx.ledger.crossfile_clusters);
    /* ★2026-12-14：库里对「这卷要不要检查」的**三态结论**（驱动只转发这条）。 */
    {
        stfs_meta_volume_status_t vst;

        memset(&vst, 0, sizeof(vst));
        vst.struct_size = (uint32_t)sizeof(vst);
        if (stfs_meta_volume_status(v->volume, &vst) == STFS_OK) {
            printf("dirty: verdict=%u dirty=%u reasons=0x%X needs_replay=%u\n",
                   (unsigned)vst.dirty_verdict, (unsigned)vst.dirty,
                   (unsigned)vst.dirty_reasons, (unsigned)vst.needs_replay);
        }
    }
    return 0;
}

/*
 * volinfo rw —— **只**打印挂载回报的卷属性（`vol_attrs` 的十六进制 + 两个脏位）。
 *
 * 为什么必须单开一条命令：`probe` 的契约是"**零写**"，而"可写挂载上报的
 * `vol_attrs`"必须能被单独观测 —— 40 的挂载路径会**就地修好**落後的副副本
 * （`ledger.c` 的 5c 段），"修完之后、同一个挂载期内还报不报脏"正是脏位生产者
 * 的**清除负对照**（不允许"修了就顺手把脏位擦了"）。只读 `probe` 看不到这一幕。
 *
 * 代价如实写在这里：本命令**会写盘**（RW 挂载本身 + 可能的副副本重建），
 * 所以它是 USE_CMD_RW、参数只收 `rw`，不给"看起来只读"的形态。
 */
static int cmd_volinfo(use_vol_t *v)
{
    stfs_volume_info_t info;
    stfs_status_t rc;
    uint64_t attrs;

    printf("=== volinfo（读写挂载；会写盘）===\n");
    rc = vol_mount_rw_safe(v, &info);
    rc_print("mount(rw)", rc);
    if (rc != STFS_OK) {
        return 1;
    }
    attrs = (uint64_t)info.vol_attrs;
    {
        stfs_meta_volume_status_t vst;

        memset(&vst, 0, sizeof(vst));
        vst.struct_size = (uint32_t)sizeof(vst);
        if (stfs_meta_volume_status(v->volume, &vst) == STFS_OK) {
            printf("volinfo-lib: verdict=%u dirty=%u reasons=0x%X needs_replay=%u\n",
                   (unsigned)vst.dirty_verdict, (unsigned)vst.dirty,
                   (unsigned)vst.dirty_reasons, (unsigned)vst.needs_replay);
        }
    }
    printf("volinfo: vol_attrs=0x%llX dirty_from_crash=%u needs_replay=%u"
           " read_only_mounted=%u has_secondary=%u\n",
           (unsigned long long)attrs,
           (unsigned)(((attrs & (uint64_t)STFS_VOLATTR_DIRTY_FROM_CRASH) != 0ull) ? 1u : 0u),
           (unsigned)(((attrs & (uint64_t)STFS_VOLATTR_NEEDS_REPLAY) != 0ull) ? 1u : 0u),
           (unsigned)(((attrs & (uint64_t)STFS_VOLATTR_READ_ONLY_MOUNTED) != 0ull) ? 1u : 0u),
           (unsigned)(((attrs & (uint64_t)STFS_VOLATTR_HAS_SECONDARY_LEDGER) != 0ull) ? 1u : 0u));
    return 0;
}

/*
 * identify —— **库的轻量身份入口**（`stfs_meta_identify_probe`，也就是驱动经
 *   `volume_identify` 到达的同一个函数）：不建卷上下文、不写盘，只读 VBR 魔数 →
 *   总账 v1 → 扩展记录。三态：rc=OK+is_stfs=1（是我的）/ rc=OK+is_stfs=0（不是我的）
 *   / rc=CORRUPT（是我的但坏了）。
 * 同时打印**读了几次、多少字节、多少毫秒** —— 这是「下沉的 I/O 代价」的可复核读数：
 *   改前早门/晚门只读 1 个扇区；改后一次识别是 ≥3 次扇区读 + 一次总账解析。
 */
/* 计数包装：identify 的 I/O 代价要能**实测**（读了几次/多少字节），不能靠"应该不多"。
 * 包一层 read 回调直接数，不依赖 --debug 开关或守卫是否已装。 */
typedef struct use_idcnt {
    stfs_sp_device_t sp;
    stfs_sp_device_t *inner;
    uint64_t reads;
    uint64_t bytes;
} use_idcnt_t;

static stfs_status_t use_id_count_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                       uint8_t *buf, uint32_t timeout_ms,
                                       uint32_t *sectors_done, uint32_t *timed_out)
{
    use_idcnt_t *c = (use_idcnt_t *)dev->cookie;

    c->reads += 1u;
    c->bytes += (uint64_t)count * 512ull;
    return c->inner->read_sectors(c->inner, lba, count, buf, timeout_ms,
                                  sectors_done, timed_out);
}

static int cmd_identify(use_vol_t *v)
{
    stfs_st_context_t st;
    stfs_volume_identity_t idv;
    stfs_status_t rc;
    use_idcnt_t cnt;
    double t0, ms;

    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    st.safe.struct_size = (uint32_t)sizeof(st.safe);
    memset(&cnt, 0, sizeof(cnt));
    cnt.sp = v->vdev;
    cnt.sp.cookie = &cnt;
    cnt.sp.read_sectors = use_id_count_read;
    cnt.inner = &v->vdev;
    st.safe.device = (stfs_handle_t)(uintptr_t)&cnt.sp;
    st.safe.cluster_size = STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
    st.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    st.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    st.partition_sectors = v->volume_sectors;
    memset(&idv, 0, sizeof(idv));
    idv.struct_size = (uint32_t)sizeof(idv);
    t0 = use_now_s();
    rc = stfs_meta_identify_probe(&st, &idv);
    ms = (use_now_s() - t0) * 1000.0;
    printf("identify: rc=%d is_stfs=%u uuid=", (int)rc, (unsigned)idv.is_stfs);
    {
        uint32_t ui;

        for (ui = 0u; ui < 16u; ui++) { printf("%02x", (unsigned)idv.uuid[ui]); }
    }
    printf(" cluster=%u fmt_disk=%u fmt_meta=%u fmt_stor=%u fmt_jrn=%u total_sectors=%llu"
           " reads=%llu read_bytes=%llu ms=%.3f\n",
           (unsigned)idv.cluster_size, (unsigned)idv.format_version_disk,
           (unsigned)idv.format_version_meta, (unsigned)idv.format_version_storage,
           (unsigned)idv.format_version_journal,
           (unsigned long long)idv.total_sectors,
           (unsigned long long)cnt.reads,
           (unsigned long long)cnt.bytes, ms);
    return (rc == STFS_OK) ? 0 : 1;
}
static int cmd_ledger(use_vol_t *v)
{
    stfs_volume_info_t info;
    stfs_meta_ledger_verify_result_t ver;
    stfs_meta_boot_probe_result_t bp;
    stfs_status_t rc;
    int bad = 0;

    printf("=== ledger（只读总账核验，**零写**）===\n");
    rc = vol_mount(v, 1u, 1u, &info);
    rc_print("mount(read-only)", rc);
    if (rc != STFS_OK) {
        return 1;
    }
    memset(&ver, 0, sizeof(ver));
    ver.struct_size = (uint32_t)sizeof(ver);
    rc = stfs_meta_ledger_verify(&v->mctx, (uint32_t)STFS_CHECK_LEDGER, &ver);
    rc_print("ledger_verify", rc);
    if (rc != STFS_OK) { bad = 1; }
    printf("  ledger: primary_ok=%u secondary_ok=%u ext_primary_ok=%u ext_secondary_ok=%u "
           "txn_id_match=%u copies_differ=%u (THIS is the two-copy comparison) "
               "primary_seq=%llu secondary_seq=%llu (per-copy counters, NOT the comparison)\n",
           (unsigned)ver.primary_ok, (unsigned)ver.secondary_ok,
           (unsigned)ver.ext_primary_ok, (unsigned)ver.ext_secondary_ok,
           (unsigned)ver.txn_id_match, (unsigned)ver.copies_differ,
           (unsigned long long)ver.primary_txn_id, (unsigned long long)ver.secondary_txn_id);
    memset(&bp, 0, sizeof(bp));
    bp.struct_size = (uint32_t)sizeof(bp);
    rc = stfs_meta_boot_probe(&v->mctx, &bp);
    rc_print("boot_table", rc);
    if (rc != STFS_OK) { bad = 1; }
    printf("  boot: entries=%u kernel=%u bootable=%u from_secondary=%u\n",
           (unsigned)bp.entry_count, (unsigned)bp.kernel_entries,
           (unsigned)bp.bootable, (unsigned)bp.from_secondary);
    printf("  tables_present=%u subject_table=%u+%u\n", (unsigned)v->mctx.tables_present,
           (unsigned)v->mctx.ledger.subject_table_cluster,
           (unsigned)v->mctx.ledger.subject_table_clusters);
    /*
     * ⚠️ `ledger_verify` 可能**返回 OK 而自述"不可信"**：篡改总账扩展里的表簇数时，
     * 记录本身 CRC 自洽、交叉校验失败 ⇒ 返回 OK，但 `primary_ok/secondary_ok/
     * ext_*_ok/txn_id_match` 全是 0。旧版只看返回码 ⇒ 打印"ledger_result: OK"
     * 而上面每个字段都是 0 = **假通过**（实测当场抓到）。这里按**自述字段**判。
     */
    if (ver.primary_ok != 1u || ver.secondary_ok != 1u || ver.txn_id_match != 1u ||
        ver.ext_primary_ok != 1u || ver.ext_secondary_ok != 1u || ver.copies_differ != 0u) {
        bad = 1;
    }
    printf("ledger_result: %s\n", bad ? "PROBLEM" : "OK");
    return bad;
}

/*
 * batch：**一次挂载**里顺序执行多条写类操作（脚本文件，每行 `op a1 [a2 a3 a4]`）。
 *
 * 为什么需要（2026-11-13，GATE-ROSTER §2.23）：`pack_e2e` 的 1000 成员往返此前**每个成员起一次进程、
 * 每次重新挂载**；挂载成本随卷上成员数增长 ⇒ 整体超线性（实测 100/200/400 成员 = 51/63/134 s），
 * 1000 成员必然撞门禁 900 s 上限。**正交解：夹具问题用夹具解** —— 把 n 次挂载变成 1 次，
 * 而不是去压产品的挂载成本（那本来就是正常设计：挂载要读元数据）。
 *
 * 只支持**写类**操作（create / mkdir / rm / putfile）；读类（stat/getfile）的输出要被夹具解析，
 * 混在批处理里会让夹具逐行对位，得不偿失 ⇒ 读侧保持一次一条。
 * 输出每行 `batch: <行号> <op> rc=<rc>`，末行 `batch: done ok=<n> fail=<m>`；有失败返回 2。
 */
/* 前置声明：batch 的调用点在本文件里位于这些实现之前 */
static int cmd_mkdir(use_vol_t *v, const char *path);
static int cmd_create(use_vol_t *v, const char *path);
static int cmd_rm(use_vol_t *v, const char *path, uint32_t recursive);
static int cmd_putfile(use_vol_t *v, const char *path, const char *hostfile,
                       uint64_t offset, int have_len, uint64_t len);
static int cmd_stat(use_vol_t *v, const char *path);
static int cmd_getfile(use_vol_t *v, const char *path, const char *hostfile,
                       uint64_t offset, int have_len, uint64_t len);

static int cmd_batch(use_vol_t *v, const char *script)
{
    FILE *fp;
    char line[1024];
    unsigned lineno = 0u, ok = 0u, fail = 0u;

    if (script == NULL) {
        fprintf(stderr, "batch 需要脚本文件路径\n");
        return 2;
    }
    fp = fopen(script, "rb");
    if (fp == NULL) {
        fprintf(stderr, "batch 打不开脚本：%s\n", script);
        return 2;
    }
    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        char *save = NULL;
        char *op, *a1, *a2, *a3, *a4;
        size_t n;
        int rc = 0;

        lineno++;
        n = strlen(line);
        while (n > 0u && (line[n - 1u] == '\n' || line[n - 1u] == '\r')) { line[--n] = '\0'; }
        if (n == 0u || line[0] == '#') { continue; }
        op = strtok_r(line, " \t", &save);
        if (op == NULL) { continue; }
        a1 = strtok_r(NULL, " \t", &save);
        a2 = strtok_r(NULL, " \t", &save);
        a3 = strtok_r(NULL, " \t", &save);
        a4 = strtok_r(NULL, " \t", &save);

        if (strcmp(op, "mkdir") == 0 && a1 != NULL) {
            rc = cmd_mkdir(v, a1);
        } else if (strcmp(op, "create") == 0 && a1 != NULL) {
            rc = cmd_create(v, a1);
        } else if (strcmp(op, "rm") == 0 && a1 != NULL) {
            rc = cmd_rm(v, a1, 0u);
        } else if (strcmp(op, "stat") == 0 && a1 != NULL) {
            /* 读类也支持：夹具按 `stat_result:` 行**顺序**对位（batch 不重排、不并发） */
            rc = cmd_stat(v, a1);
        } else if (strcmp(op, "getfile") == 0 && a1 != NULL && a2 != NULL) {
            rc = cmd_getfile(v, a1, a2, 0ull, 0, 0ull);
        } else if (strcmp(op, "putfile") == 0 && a1 != NULL && a2 != NULL) {
            /* 参数顺序与 CLI 对齐：`putfile <路径> <宿主文件> <目标偏移> <长度> [源偏移]`
             * —— 第 4 个是**目标文件内**的写入偏移，源文件里的起点走全局 `g_src_offset`
             *   （与 `--src-offset` 同一变量）。第一版把源偏移当目标偏移传，
             *   结果是「写进去的都是错内容」而不是报错（pack_e2e 读回 199/200 不符）。 */
            uint64_t off = (a3 != NULL) ? (uint64_t)strtoull(a3, NULL, 10) : 0ull;
            int have_len = (a4 != NULL) ? 1 : 0;
            uint64_t len = (a4 != NULL) ? (uint64_t)strtoull(a4, NULL, 10) : 0ull;
            char *src_off_tok = strtok_r(NULL, " \t", &save);
            g_src_offset = (src_off_tok != NULL) ? (uint64_t)strtoull(src_off_tok, NULL, 10) : 0ull;
            rc = cmd_putfile(v, a1, a2, off, have_len, len);
            /* ★2026-12-03 只读取证：追加快路命中/退化计数（定义在 40/file.c）。
             *   判 ③d 必须看这个分布，不能靠黑盒计时猜。 */
            if (getenv("STFS_TRACE_FAST") != NULL) {
                fprintf(stderr, "[FAST] applied=%llu fallback=%llu\n",
                        (unsigned long long)g_stfs_dbg_fast_applied,
                        (unsigned long long)g_stfs_dbg_fast_fallback);
            }
        } else {
            fprintf(stderr, "batch: 第 %u 行不支持的操作：%s\n", lineno, op);
            rc = 2;
        }
        /*
         * ★ 每操作后**归还目录句柄**（2026-11-13）：`path_resolve()` 每解析一层就开一个目录句柄，
         *   而 `stfs.h` 里 `dir_close` 的注释自述这种泄漏会「长驻挂载慢性槽泄漏」；
         *   一次一进程的老跑法把它藏进“进程退出”，批处理里第 64 个操作（USE_SLOT_CAP）起全错。
         *   这里用**产品给的回收口** `stfs_meta_dir_close` 真正归还（不是把槽表 memset 掉糊过去）。
         */
        use_release_dirs(v);
        if (rc == 0) { ok++; } else { fail++; }
        printf("batch: %u %s rc=%d\n", lineno, op, rc);
        fflush(stdout);
    }
    (void)fclose(fp);
    printf("batch: done ok=%u fail=%u\n", ok, fail);
    return (fail == 0u) ? 0 : 2;
}

static int cmd_mkdir(use_vol_t *v, const char *path)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_file_attrs_t at;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_status_t rc;

    rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
    if (rc != STFS_OK) {
        printf("mkdir %s: 路径解析失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        return 1;
    }
    memset(&at, 0, sizeof(at));
    rc = stfs_meta_dir_create(v->volume, parent, leaf, 0u, 0u, &h, &at);
    printf("mkdir %-28s rc=%d (%s)\n", path, (int)rc, rc_name(rc));
    return (rc == STFS_OK) ? 0 : 1;
}

static int cmd_create(use_vol_t *v, const char *path)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_file_open_options_t fo;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    uint32_t created = 0u;
    stfs_status_t rc;

    rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
    if (rc != STFS_OK) {
        printf("create %s: 路径解析失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        return 1;
    }
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = parent;
    fo.component = leaf;
    fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    fo.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
    memset(&at, 0, sizeof(at));
    if (getenv("STFS_DEBUG_MAPSEG") != NULL) {
        printf("putfile-trace: file_open create path=%s\n", path);
    }
    rc = stfs_meta_file_open(v->volume, &fo, &h, &at, &created);
    printf("create %-27s rc=%d (%s) created=%u size=%llu\n", path, (int)rc, rc_name(rc),
           (unsigned)created, (unsigned long long)at.size_bytes);
    if (rc == STFS_OK) {
        use_close_file(h);
    }
    return (rc == STFS_OK) ? 0 : 1;
}

/** 建文件 + 写一段数据（单段、偏移 0）。返回 rc。 */
static stfs_status_t file_put(use_vol_t *v, const char *path, const uint8_t *data, uint32_t len,
                             uint64_t *out_written)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_file_open_options_t fo;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    uint32_t created = 0u;
    stfs_buffer_segment_t seg;
    stfs_write_options_t wo;
    stfs_write_result_t wr;
    stfs_status_t rc;

    if (out_written != NULL) { *out_written = 0u; }
    if (len > USE_FILE_MAX_BYTES) {
        /* 只在**工具**层面拒（宿主缓冲上限）。实现侧现在的边界是"卷剩余空间"，
         * 不再有 2000 B 的墙（B8 后内联上限 1992 B，更大自动走块链）—— 见文件头注释"读回"。 */
        fprintf(stderr, "拒绝：本工具单文件缓冲上限 %u B（实现侧无此上限）\n",
                (unsigned)USE_FILE_MAX_BYTES);
        return STFS_ERR_INVALID_ARG;
    }
    rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = parent;
    fo.component = leaf;
    fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    fo.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
    memset(&at, 0, sizeof(at));
    rc = stfs_meta_file_open(v->volume, &fo, &h, &at, &created);
    if (rc != STFS_OK) {
        return rc;
    }
    if (len == 0u) {
        use_close_file(h);
        return STFS_OK;
    }
    memset(&seg, 0, sizeof(seg));
    seg.offset = 0u;
    seg.length = (uint64_t)len;
    memset(&wo, 0, sizeof(wo));
    wo.struct_size = (uint32_t)sizeof(wo);
    wo.handle = h;
    wo.offset = 0u;
    wo.base = data;
    wo.segment_count = 1u;
    wo.mode = 0u;
    wo.preallocate_bytes = 0u;
    wo.sparse = g_sparse;   /* --sparse：全零块记洞、不分配簇（默认 0 = 旧行为） */
    wo.segments = &seg;
    memset(&wr, 0, sizeof(wr));
    wr.struct_size = (uint32_t)sizeof(wr);
    rc = stfs_meta_file_write(v->volume, &wo, &wr);
    if (rc == STFS_OK && out_written != NULL) {
        *out_written = wr.bytes_written;
    }
    use_close_file(h);
    return rc;
}

static int cmd_putpat(use_vol_t *v, const char *path, uint64_t bytes, uint32_t seed)
{
    uint8_t *data;
    uint64_t written = 0u;
    stfs_status_t rc;

    data = (uint8_t *)malloc((size_t)(bytes != 0u ? bytes : 1u));
    if (data == NULL) {
        return 1;
    }
    pat_fill(data, bytes, seed);
    rc = file_put(v, path, data, (uint32_t)bytes, &written);
    printf("putpat %-27s bytes=%llu seed=%u -> rc=%d (%s) written=%llu crc32c=0x%08X\n",
           path, (unsigned long long)bytes, (unsigned)seed, (int)rc, rc_name(rc),
           (unsigned long long)written,
           (unsigned)((rc == STFS_OK) ? stfs_sp_crc32c(data, (size_t)bytes) : 0u));
    free(data);
    return (rc == STFS_OK) ? 0 : 1;
}

static int cmd_put(use_vol_t *v, const char *path, const char *hostfile)
{
    FILE *f = fopen(hostfile, "rb");
    uint8_t *data;
    long n;
    uint64_t written = 0u;
    stfs_status_t rc;

    if (f == NULL) {
        fprintf(stderr, "打不开宿主文件：%s\n", hostfile);
        return 1;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 1; }
    n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 1; }
    if ((uint64_t)n > USE_FILE_MAX_BYTES) {
        fprintf(stderr, "拒绝：宿主文件 %ld B 超过本工具单文件缓冲上限 %u B\n",
                n, (unsigned)USE_FILE_MAX_BYTES);
        fclose(f);
        return 1;
    }
    data = (uint8_t *)malloc((size_t)(n != 0 ? n : 1));
    if (data == NULL) { fclose(f); return 1; }
    if (n > 0 && fread(data, 1u, (size_t)n, f) != (size_t)n) {
        free(data); fclose(f); return 1;
    }
    fclose(f);
    rc = file_put(v, path, data, (uint32_t)n, &written);
    printf("put %-29s src=%s bytes=%ld -> rc=%d (%s) written=%llu crc32c=0x%08X\n",
           path, hostfile, n, (int)rc, rc_name(rc), (unsigned long long)written,
           (unsigned)((rc == STFS_OK) ? stfs_sp_crc32c(data, (size_t)n) : 0u));
    free(data);
    return (rc == STFS_OK) ? 0 : 1;
}

/**
 * 小端 u32（工具侧独立解析盘上块头用）。
 */
static uint32_t use_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/**
 * 盘上布局的**独立**读回（不借 40 的读路径，只按审计 §5.14 的文件头/块头走）。
 *
 * 为什么保留这条路径：① 与公开面 `file_read` 互为对照（两条独立路径都同意，才排除
 * "读写两边用同一个错误约定自洽"的情形）；② 它把**结构判据**在工具侧重述一遍，
 * 于是"库说 CORRUPT"与"盘上结构确实坏了"可以分开观察。
 *
 * ★ T12：v2 文件（`map_version == 1`）的块头**物理删除了 `next`**（`[used][flags][crc][reserved]`）
 *   ⇒ **不能再顺着 `next` 走链**（那条路对 v2 必然"链长与 block_count 不符" ✗）。
 *   v2 的块序真相在**位置映射**里（P1）⇒ 这里改走映射：**直接调用库的唯一实现**
 *   `stfs_meta_file_map_load()` 拿段表 ✓ —— **不在工具侧复刻映射格式、也不自己重算块头 CRC** ✗
 *   （复刻=第二套实现，两处一旦漂移就再也分不开"库错"还是"盘坏" ✓）。
 *   旧格式（`map_version == 0`）**没有**"顺着 next 走链"这条读路径（REV:2026-12-02-3：
 *   V1 兼容允许撤）⇒ 走到文件尾那个分支时**如实报坏卷**，不按链猜（见函数末尾）。
 * 返回 0 = 成功（`out` 里是 `size` 字节）；非 0 时 `*why` 指向原因（静态字符串）。
 */
static int disk_read_payload_data(use_vol_t *v, const uint8_t *payload, uint32_t payload_len,
                                 uint64_t size, uint8_t *out, const char **why)
{
    stfs_meta_file_head_t fh;
    uint64_t payload_bytes = (uint64_t)v->cluster_size - STFS_STORAGE_CLUSTER_HEAD_BYTES;
    uint32_t cap = (uint32_t)(payload_bytes - STFS_META_FILE_BLOCKHEAD_BYTES);
    stfs_status_t rc;

    rc = stfs_meta_filehead_validate(payload, payload_len, &fh);
    if (rc != STFS_OK) { *why = "文件头校验不过"; return 1; }
    if (size == 0u) { return 0; }
    if (fh.block_kind == 0u) { *why = "size>0 但块种类 = 0（无数据）"; return 1; }
    if (fh.first_blk != 0u &&
        fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK && fh.map_blk != 0u) {
        /*
         * ★ T12 · v2 分支：块序 = 位置映射（库的唯一实现给段表 ✓），块头按 **v2 布局**读
         *   （`used@0` / `flags@4`；`crc@8` 的自校验由库那次 `file_map_load → file_block_read_hdr`
         *   完成 ✓，工具侧只做**结构**判据 ⇒ 不重造 CRC ✓）。
         */
        stfs_cluster_t mfirst[STFS_META_MAP_MAX_RUNS];
        uint32_t mlen[STFS_META_MAP_MAX_RUNS];
        uint32_t mn = 0u;
        uint32_t i, j, k = 0u;
        uint32_t total = 0u;
        uint64_t off = 0u;

        rc = stfs_meta_file_map_load(v->volume, fh.map_blk, mfirst, mlen, &mn);
        if (rc != STFS_OK) { *why = "位置映射块读/校验失败"; return 1; }
        if (mn == 0u) { *why = "位置映射段数为 0"; return 1; }
        if (mfirst[0] != fh.first_blk) { *why = "映射首段 != 文件头 first_blk"; return 1; }
        for (i = 0u; i < mn; i++) {
            if (mlen[i] == 0u) { *why = "映射里有 0 长度段"; return 1; }
            total += mlen[i];
        }
        if (total != fh.block_count) { *why = "段长之和与 block_count 不符"; return 1; }
        printf("  disk_layout          : v2 位置映射 map_blk=%llu 段数=%u block_count=%u 块容量=%u\n",
               (unsigned long long)fh.map_blk, (unsigned)mn, (unsigned)fh.block_count,
               (unsigned)cap);
        for (i = 0u; i < mn; i++) {
            for (j = 0u; j < mlen[i]; j++) {
                stfs_cluster_t c = mfirst[i] + j;
                uint8_t bh[STFS_META_FILE_BLOCKHEAD_BYTES];
                stfs_st_io_options_t io;
                stfs_st_io_result_t res;
                uint32_t used;

                if (c == 0u || (uint64_t)c >= v->mctx.storage.cluster_count) {
                    *why = "映射里的簇号越界";
                    return 1;
                }
                memset(&io, 0, sizeof(io));
                io.struct_size = (uint32_t)sizeof(io);
                io.offset = (uint64_t)c * payload_bytes;
                io.length = STFS_META_FILE_BLOCKHEAD_BYTES;
                io.buf = bh;
                io.buf_len = STFS_META_FILE_BLOCKHEAD_BYTES;
                io.verify = (uint32_t)STFS_VERIFY_CRC32C;
                memset(&res, 0, sizeof(res));
                res.struct_size = (uint32_t)sizeof(res);
                rc = stfs_st_read(v->mctx.storage_handle, &io, &res);
                if (rc != STFS_OK) { *why = "块头读/簇头 CRC 校验失败"; return 1; }
                used = use_rd32(bh + STFS_META_FILE_BLOCK_V2_OFF_USED);
                if (used > cap) { *why = "块内长度超过容量"; return 1; }
                if (k + 1u < fh.block_count) {
                    if (used != cap) {
                        *why = "块序与 block_count 不符（非末块不满）";
                        return 1;
                    }
                }
                if (off + (uint64_t)used > size) {
                    used = (uint32_t)(size - off);   /* 只取权威尺寸范围内的那一段 */
                }
                if (used > 0u) {
                    memset(&io, 0, sizeof(io));
                    io.struct_size = (uint32_t)sizeof(io);
                    io.offset = (uint64_t)c * payload_bytes + STFS_META_FILE_BLOCKHEAD_BYTES;
                    io.length = used;
                    io.buf = out + (size_t)off;
                    io.buf_len = used;
                    io.verify = (uint32_t)STFS_VERIFY_CRC32C;
                    memset(&res, 0, sizeof(res));
                    res.struct_size = (uint32_t)sizeof(res);
                    rc = stfs_st_read(v->mctx.storage_handle, &io, &res);
                    if (rc != STFS_OK) { *why = "块数据读/簇头 CRC 校验失败"; return 1; }
                }
                off += (uint64_t)used;
                k += 1u;
            }
        }
        if (off != size) { *why = "块总长 != 权威尺寸"; return 1; }
        return 0;
    }
    if (fh.first_blk == 0u) {
        uint64_t avail = (payload_len > (STFS_META_FILEHEAD_BYTES + STFS_META_FILE_BLOCKHEAD_BYTES))
                             ? (uint64_t)(payload_len - STFS_META_FILEHEAD_BYTES -
                                          STFS_META_FILE_BLOCKHEAD_BYTES)
                             : 0u;
        if (size > avail) { *why = "载荷内数据区装不下声明尺寸"; return 1; }
        memcpy(out, payload + STFS_META_FILEHEAD_BYTES + STFS_META_FILE_BLOCKHEAD_BYTES,
               (size_t)size);
        printf("  disk_layout          : 载荷内单块（first_blk=0, block_count=%u, "
               "块头 used=%u）\n",
               (unsigned)fh.block_count,
               (unsigned)use_rd32(payload + STFS_META_FILEHEAD_BYTES +
                                  STFS_META_FILE_BLOCK_OFF_USED));
        return 0;
    }
    /* 批 R1-v1退役：**独立簇文件必有位置映射**（没有映射的旧 v1 链字节在包 40 的
     * `stfs_meta_filehead_validate` 就按 `CORRUPT` 拒掉——单一格式不按布局字段分叉）⇒ 本工具
     * **不再保留**"自己顺着 `next_blk` 走一遍链"的第二份实现（§H.2：删除优先，不留两套解释）。
     * 走到这里即头/映射自相矛盾 ⇒ 如实报坏卷，绝不按链猜。 */
    *why = "独立簇文件缺位置映射（v1 内嵌链已退役）⇒ 按坏卷拒绝";
    return 1;
}

/**
 * `get`：读回并比对。
 *   ① 公开面 `stfs_meta_file_read()`：返回码与 bytes_read **如实打印**（库的结论）；
 *   ② 盘上布局**独立**读回（同一份数据，另一条路径）；
 * 两条路径都要与期望模式逐字节 + CRC32C 一致，且互相一致。
 */
static int cmd_get(use_vol_t *v, const char *path, int have_seed, uint32_t seed, const char *outpath)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    stfs_dir_entry_t ent;
    uint8_t payload[STFS_META_FILE_PAYLOAD_BYTES];
    uint8_t *via_api = NULL;
    uint8_t *from_disk = NULL;
    uint8_t *expect = NULL;
    stfs_read_options_t ro;
    stfs_read_result_t rr;
    stfs_buffer_segment_t seg;
    stfs_meta_file_head_t fh;
    uint32_t got = 0u;
    uint64_t n = 0u;
    stfs_gen_t gen = 0u;
    stfs_status_t rc;
    stfs_status_t rrc = STFS_ERR_NOT_SUPPORTED;
    uint32_t api_ok = 0u;
    uint32_t disk_ok = 0u;
    const char *why = "";
    int bad = 0;

    char *namebuf = (char *)malloc(STFS_META_MAX_NAME_BYTES + 2u);
    if (namebuf == NULL) { return 1; }
    rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
    if (rc != STFS_OK) {
        printf("get %s: 路径解析失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        free(namebuf);
        return 1;
    }
    memset(&ent, 0, sizeof(ent));
    rc = dir_find(v, parent, leaf, &ent, namebuf, STFS_META_MAX_NAME_BYTES + 1u);
    if (rc != STFS_OK) {
        printf("get %s: 目录项查找失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        free(namebuf);
        return 1;
    }
    if (ent.class_ == 1u) {
        printf("get %s: 是目录，不是文件（class_=1）\n", path);
        free(namebuf);
        return 1;
    }
    memset(&at, 0, sizeof(at));
    rc = file_open_exist(v, parent, leaf, &h, &at);
    if (rc != STFS_OK) {
        printf("  file_open            : rc=%d (%s)\n", (int)rc, rc_name(rc));
        free(namebuf);
        return 1;
    }
    n = at.size_bytes;
    if (n > USE_FILE_MAX_BYTES) {
        printf("get %s: size=%llu 超过本工具缓冲上限 %u B ⇒ 放弃（不假装读过）\n", path,
               (unsigned long long)n, (unsigned)USE_FILE_MAX_BYTES);
        use_close_file(h);
        free(namebuf);
        return 1;
    }
    via_api = (uint8_t *)malloc((size_t)(n != 0u ? n : 1u));
    from_disk = (uint8_t *)malloc((size_t)(n != 0u ? n : 1u));
    expect = (uint8_t *)malloc((size_t)(n != 0u ? n : 1u));
    if (via_api == NULL || from_disk == NULL || expect == NULL) {
        free(via_api); free(from_disk); free(expect);
        use_close_file(h);
        free(namebuf);
        return 1;
    }
    memset(via_api, 0, (size_t)(n != 0u ? n : 1u));
    memset(from_disk, 0, (size_t)(n != 0u ? n : 1u));

    /* ---- ① 公开面：如实调用 + 如实打印 ---------------------------------- */
    memset(&seg, 0, sizeof(seg));
    seg.offset = 0u;
    seg.length = n;
    memset(&ro, 0, sizeof(ro));
    ro.struct_size = (uint32_t)sizeof(ro);
    ro.handle = h;
    ro.offset = 0u;
    ro.base = via_api;
    ro.segment_count = 1u;
    ro.segments = &seg;
    ro.allow_partial = 1u;
    memset(&rr, 0, sizeof(rr));
    rr.struct_size = (uint32_t)sizeof(rr);
    rrc = stfs_meta_file_read(v->volume, &ro, &rr);
    api_ok = (rrc == STFS_OK && rr.bytes_read == n) ? 1u : 0u;
    printf("  file_read(公开面)    : rc=%d (%s)  bytes_read=%llu / size=%llu  %s\n",
           (int)rrc, rc_name(rrc), (unsigned long long)rr.bytes_read, (unsigned long long)n,
           api_ok ? "<-- **API 语义读回**：OK" : "<-- **API 语义读回**：不完整/失败");
    if (!api_ok) { bad = 1; }
    use_close_file(h);

    /* ---- ② 盘上布局：独立读回 ------------------------------------------- */
    rc = stfs_meta_subject_read(v->volume, &ent.subject, payload, (uint32_t)sizeof(payload), &got,
                               &gen);
    printf("  subject_read(盘上)   : rc=%d (%s)  payload_bytes=%u  gen=%llu\n",
           (int)rc, rc_name(rc), (unsigned)got, (unsigned long long)gen);
    if (rc != STFS_OK || got < STFS_META_FILEHEAD_BYTES) {
        printf("  载荷过小/读失败，无法解析文件头\n");
        bad = 1;
    } else {
        /*
         * 批 R1-v1退役：`stfs_meta_filehead_validate()` 失败时**不写** `*out`（这是既有 API
         * 语义：失败即"没有结论"）。所以这里先清零再调用 —— 否则失败路径会把**栈上的野值**
         * 当"文件头字段"打印出来（那是"编数字"，违反透明即义务）。
         */
        memset(&fh, 0, sizeof(fh));
        rc = stfs_meta_filehead_validate(payload, got, &fh);
        printf("  file_head            : rc=%d (%s) magic=0x%08X ver=%u block_kind=%u "
               "first_blk/block_count=%llu/%u flags=0x%X\n",
               (int)rc, rc_name(rc), (unsigned)fh.magic, (unsigned)fh.version,
               (unsigned)fh.block_kind, (unsigned long long)fh.first_blk,
               (unsigned)fh.block_count, (unsigned)fh.flags);
        if (rc != STFS_OK) {
            bad = 1;
        } else if (disk_read_payload_data(v, payload, got, n, from_disk, &why) != 0) {
            printf("  disk_read            : FAILED —— %s\n", why);
            bad = 1;
        } else {
            disk_ok = 1u;
            printf("  disk_read            : OK（独立按块头走链，%llu B）\n",
                   (unsigned long long)n);
        }
    }

    /* ---- ③ 比对：期望模式 / 两条路径互相一致 ---------------------------- */
    if (have_seed && n > 0u) {
        uint32_t i;
        uint32_t first_bad = 0xFFFFFFFFu;
        pat_fill(expect, n, seed);
        if (disk_ok) {
            for (i = 0u; i < (uint32_t)n; i++) {
                if (expect[i] != from_disk[i]) { first_bad = i; break; }
            }
            if (first_bad == 0xFFFFFFFFu) {
                printf("  盘上逐字节比对       : MATCH（%llu B 全部相同）\n",
                       (unsigned long long)n);
            } else {
                printf("  盘上逐字节比对       : MISMATCH @%u（期望 0x%02X，实际 0x%02X）\n",
                       (unsigned)first_bad, (unsigned)expect[first_bad],
                       (unsigned)from_disk[first_bad]);
                bad = 1;
            }
            if (stfs_sp_crc32c(expect, (size_t)n) != stfs_sp_crc32c(from_disk, (size_t)n)) {
                printf("  盘上 CRC32C          : MISMATCH\n");
                bad = 1;
            } else {
                printf("  盘上 CRC32C          : MATCH（0x%08X）\n",
                       (unsigned)stfs_sp_crc32c(from_disk, (size_t)n));
            }
        }
        if (api_ok) {
            first_bad = 0xFFFFFFFFu;
            for (i = 0u; i < (uint32_t)n; i++) {
                if (expect[i] != via_api[i]) { first_bad = i; break; }
            }
            if (first_bad == 0xFFFFFFFFu) {
                printf("  file_read 逐字节比对 : MATCH（%llu B 全部相同）\n",
                       (unsigned long long)n);
            } else {
                printf("  file_read 逐字节比对 : MISMATCH @%u（期望 0x%02X，实际 0x%02X）\n",
                       (unsigned)first_bad, (unsigned)expect[first_bad], (unsigned)via_api[first_bad]);
                bad = 1;
            }
            if (stfs_sp_crc32c(expect, (size_t)n) != stfs_sp_crc32c(via_api, (size_t)n)) {
                printf("  file_read CRC32C     : MISMATCH\n");
                bad = 1;
            } else {
                printf("  file_read CRC32C     : MATCH（0x%08X）\n",
                       (unsigned)stfs_sp_crc32c(via_api, (size_t)n));
            }
        }
    }
    if (api_ok && disk_ok) {
        uint32_t i;
        uint32_t diff = 0u;
        for (i = 0u; i < (uint32_t)n; i++) {
            if (via_api[i] != from_disk[i]) { diff = 1u; break; }
        }
        printf("  两条路径互相一致     : %s\n", diff ? "MISMATCH" : "MATCH");
        if (diff) { bad = 1; }
    }
    if (outpath != NULL) {
        const uint8_t *src = api_ok ? via_api : (disk_ok ? from_disk : NULL);
        FILE *f = fopen(outpath, "wb");
        if (f == NULL || src == NULL) {
            printf("  落盘                 : 失败（%s）\n", outpath);
            bad = 1;
            if (f != NULL) { fclose(f); }
        } else {
            if (n > 0u && fwrite(src, 1u, (size_t)n, f) != (size_t)n) { bad = 1; }
            fclose(f);
            printf("  落盘                 : %s (%llu B, 来源=%s)，可用 sha256 在宿主侧独立比对\n",
                   outpath, (unsigned long long)n, api_ok ? "file_read" : "盘上独立读回");
        }
    }
    free(via_api);
    free(from_disk);
    free(expect);
    printf("get_result: %s\n", bad ? "MISMATCH" : "OK");
    free(namebuf);
    return bad;
}

static int cmd_ls(use_vol_t *v, const char *path)
{
    stfs_handle_t parent;
    stfs_dir_enum_options_t eo;
    stfs_dir_enum_result_t er;
    stfs_dir_entry_t *ents;
    stfs_handle_t dirh;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    uint32_t total = 0u;
    stfs_cursor_t cur;
    stfs_status_t rc;
    uint32_t guard;

    if (path == NULL || strcmp(path, "/") == 0) {
        dirh = v->volume;                 /* 根 */
        printf("ls /\n");
    } else {
        rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
        if (rc != STFS_OK) {
            printf("ls %s: 路径解析失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
            return 1;
        }
        {
            stfs_dir_entry_t e;
            memset(&e, 0, sizeof(e));
            rc = dir_find(v, parent, leaf, &e, NULL, 0u);
            if (rc != STFS_OK || e.class_ != 1u) {
                printf("ls %s: 不是目录（rc=%d %s）\n", path, (int)rc, rc_name(rc));
                return 1;
            }
            rc = dir_open_child(v, &e.subject, &dirh);
            if (rc != STFS_OK) { return 1; }
        }
        printf("ls %s\n", path);
    }
    ents = (stfs_dir_entry_t *)malloc(sizeof(stfs_dir_entry_t) * USE_ENUM_MAX);
    if (ents == NULL) { return 1; }
    memset(&cur, 0, sizeof(cur));
    for (guard = 0u; guard < USE_ENUM_PAGES; guard++) {
        uint32_t i;
        memset(ents, 0, sizeof(stfs_dir_entry_t) * USE_ENUM_MAX);
        memset(&er, 0, sizeof(er));
        er.struct_size = (uint32_t)sizeof(er);
        er.entries = ents;
        memset(&eo, 0, sizeof(eo));
        eo.struct_size = (uint32_t)sizeof(eo);
        eo.handle = dirh;
        eo.max_entries = USE_ENUM_MAX;
        eo.want_subjects = 1u;
        eo.cursor = (guard == 0u) ? NULL : &cur;
        rc = stfs_meta_dir_enum(v->volume, &eo, &er);
        if (rc == STFS_ERR_NOT_FOUND) { rc = STFS_OK; break; }
        if (rc != STFS_OK) {
            printf("  dir_enum rc=%d (%s)\n", (int)rc, rc_name(rc));
            break;
        }
        for (i = 0u; i < er.entry_count; i++) {
            /* 名字非 NUL 终止 ⇒ 显式按 name_len 打印 */
            printf("  %-6s %-28.*s size=%llu subject={kind=%u a=%llu b=%u}\n",
                   (ents[i].class_ == 1u) ? "[DIR]" : "[FILE]",
                   (int)ents[i].name_len, ents[i].name,
                   (unsigned long long)ents[i].size_bytes,
                   (unsigned)ents[i].subject.kind, (unsigned long long)ents[i].subject.a,
                   (unsigned)ents[i].subject.b);
            total++;
        }
        if (er.cursor.more == 0u) { break; }
        cur = er.cursor;
    }
    printf("ls: %u entries\n", (unsigned)total);
    free(ents);
    return 0;
}

static int cmd_stat(use_vol_t *v, const char *path)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    stfs_dir_entry_t ent;
    stfs_status_t rc;

    rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
    if (rc != STFS_OK) {
        printf("stat %s: 路径解析失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        return 1;
    }
    memset(&ent, 0, sizeof(ent));
    rc = dir_find(v, parent, leaf, &ent, NULL, 0u);
    if (rc != STFS_OK) {
        printf("stat %s: 未找到（rc=%d %s）\n", path, (int)rc, rc_name(rc));
        return 1;
    }
    if (ent.class_ == 1u) {
        printf("stat %s: [DIR] subject={kind=%u a=%llu b=%u} name_len=%u\n", path,
               (unsigned)ent.subject.kind, (unsigned long long)ent.subject.a,
               (unsigned)ent.subject.b, (unsigned)ent.name_len);
        return 0;
    }
    memset(&at, 0, sizeof(at));
    rc = file_open_exist(v, parent, leaf, &h, &at);
    if (rc != STFS_OK) {
        printf("stat %s: file_open 失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        return 1;
    }
    printf("stat %s: [FILE] size=%llu alloc=%llu reserved=%llu class=%u file_id=%llu "
           "link_count=%u created_ns=%lld modified_ns=%lld\n",
           path, (unsigned long long)at.size_bytes, (unsigned long long)at.alloc_bytes,
           (unsigned long long)at.reserved_bytes, (unsigned)at.class_,
           (unsigned long long)at.file_id, (unsigned)at.link_count,
           (long long)at.created_ns, (long long)at.modified_ns);
    {
        /*
         * B2 6-α：**档位如实可见** —— pack 成员 = `map_version == 2`（`first_blk` = pack 首簇、
         * `map_blk == 0`）；独立簇 = 1；载荷内 = 0。验收脚本靠这一行判"打包了没有"，不靠猜。
         */
        uint8_t payload[STFS_META_FILE_PAYLOAD_BYTES];
        stfs_meta_file_head_t fh;
        uint32_t got = 0u;
        stfs_gen_t gen = 0u;
        stfs_status_t hrc;

        memset(&fh, 0, sizeof(fh));
        memset(payload, 0, sizeof(payload));
        hrc = stfs_meta_subject_read(v->volume, &ent.subject, payload,
                                     (uint32_t)sizeof(payload), &got, &gen);
        if (hrc == STFS_OK) {
            hrc = stfs_meta_filehead_validate(payload, got, &fh);
        }
        printf("stat %s: file_head rc=%d (%s) block_kind=%u first_blk=%llu block_count=%u "
               "map_version=%u map_blk=%llu gen=%llu\n",
               path, (int)hrc, rc_name(hrc), (unsigned)fh.block_kind,
               (unsigned long long)fh.first_blk, (unsigned)fh.block_count,
               (unsigned)fh.map_version, (unsigned long long)fh.map_blk,
               (unsigned long long)gen);
        printf("stat_result: %s size=%llu file_id=%llu rc=%d block_kind=%u first_blk=%llu "
               "block_count=%u map_version=%u map_blk=%llu\n",
               (hrc == STFS_OK) ? "OK" : "FAILED", (unsigned long long)at.size_bytes,
               (unsigned long long)at.file_id, (int)hrc, (unsigned)fh.block_kind,
               (unsigned long long)fh.first_blk, (unsigned)fh.block_count,
               (unsigned)fh.map_version, (unsigned long long)fh.map_blk);
    }
    use_close_file(h);
    return 0;
}

static int cmd_rm(use_vol_t *v, const char *path, uint32_t recursive)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_dir_entry_t ent;
    stfs_subject_t affected[8];
    uint32_t ac = 8u;
    uint32_t rec;
    stfs_status_t rc;

    rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
    if (rc != STFS_OK) {
        printf("rm %s: 路径解析失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        return 1;
    }
    memset(&ent, 0, sizeof(ent));
    rc = dir_find(v, parent, leaf, &ent, NULL, 0u);
    if (rc != STFS_OK) {
        printf("rm %s: 未找到（rc=%d %s）\n", path, (int)rc, rc_name(rc));
        return 1;
    }
    /* 40 的契约：非目录传 recursive != 0 ⇒ NOT_DIR；目录非空且 recursive == 0 ⇒ DIR_NOT_EMPTY。 */
    rec = (ent.class_ == 1u) ? (recursive ? 1u : 0u) : 0u;
    if (rec != 0u) {
        /* ★ 2026-12-15：目录递归删除走设计指明的**整树删除**面（meta.h「裁定 1」）：
         *   · stfs_meta_tree_delete：只写父目录那一条目录项（打 TREE 标记），
         *     一次提交整棵子树从命名空间消失，代价与子树规模无关；
         *   · stfs_meta_tree_percolate：空闲时**向下渗透**，按有界预算把节点落成墓碑、
         *     经 B10 脚印/冷却通道交还簇（整块蒸发）。
         *   改前这里调 stfs_meta_dir_remove(recursive=1)——它只墓碑父条目那一条，
         *   子树对象今天无人回收（meta.h:2535-2537 自述），删除把簇永久留在盘上。
         *   这两条 40 公开面此前**只有测试调用**（生产调用者 0）；本工具是首个产品调用点，
         *   触发条件明确：用户对目录执行 `rm <path> --recursive`。 */
        stfs_meta_tree_delete_result_t td;
        stfs_meta_tree_percolate_result_t pr;
        uint32_t rounds = 0u;
        uint32_t nodes = 0u;
        uint32_t roots = 0u;
        uint32_t pending_left = 0u;
        uint64_t released = 0u;
        stfs_status_t drc;

        memset(&td, 0, sizeof(td));
        td.struct_size = (uint32_t)sizeof(td);
        rc = stfs_meta_tree_delete(v->volume, parent, leaf, &td);
        if (rc != STFS_OK) {
            printf("rm %-30s rc=%d (%s) tree_delete 失败\n", path, (int)rc, rc_name(rc));
            return 1;
        }
        /* 有界预算、多次调用直到 pending 归零（与 40 用例同口径；轮数封顶避免挂死）。 */
        for (rounds = 0u; rounds < 4096u; ) {
            memset(&pr, 0, sizeof(pr));
            pr.struct_size = (uint32_t)sizeof(pr);
            drc = stfs_meta_tree_percolate(v->volume, 64u, &pr);
            rounds++;                       /* 迭代次数 = 真调用的渗透轮数 */
            if (drc != STFS_OK) {
                rc = drc;
                break;
            }
            nodes += pr.nodes_reclaimed;
            roots += pr.roots_evaporated;
            released += pr.clusters_released;
            pending_left = pr.pending_roots;
            if (pr.pending_roots == 0u) {
                break;
            }
        }
        printf("rm_tree %-25s rc=%d (%s) marked=%u pending_before=%u pending=%u "
               "nodes_reclaimed=%u roots_evaporated=%u clusters_released=%llu rounds=%u\n",
               path, (int)rc, rc_name(rc), (unsigned)td.marked,
               (unsigned)td.pending, (unsigned)pending_left, (unsigned)nodes,
               (unsigned)roots, (unsigned long long)released, (unsigned)rounds);
        return (rc == STFS_OK && pending_left == 0u) ? 0 : 1;
    }
    memset(affected, 0, sizeof(affected));
    rc = stfs_meta_dir_remove(v->volume, parent, leaf, rec, 0u, affected, &ac);
    printf("rm %-30s rc=%d (%s) affected=%u\n", path, (int)rc, rc_name(rc), (unsigned)ac);
    return (rc == STFS_OK) ? 0 : 1;
}

/**
 * `media-bulk`：**介质级**（非文件级）多 MiB 写入 → 读回 → 逐字节 + CRC32C 比对。
 *
 * 为什么要有它：文件级多 MiB 被包 40 的数据链缺口挡住（见文件头说明），但
 * "承载抽象 + 真实介质能搬多 MiB 数据且自洽"这件事本身必须被证明。本节落在
 * **介质设备**上（不做偏移包装），用显式 `--at-lba` 定位，绝不动卷内已用区域。
 */
static int cmd_media_bulk(use_vol_t *v, uint32_t mib, uint64_t at_lba)
{
    uint64_t sectors = (uint64_t)mib * 1024u * 1024u / USE_SECTOR;
    uint32_t chunk_sectors = 2048u;               /* 1 MiB 一块 */
    uint8_t *wbuf;
    uint8_t *rbuf;
    uint64_t done = 0u;
    uint32_t crc_w = 0u, crc_r = 0u;
    uint32_t i;
    uint32_t *wcrc;
    uint32_t blocks;
    stfs_status_t rc;
    int bad = 0;

    if (v->kind == CARRIER_PHYS) {
        fprintf(stderr,
                "拒绝：`media-bulk` 在**物理盘**上是裸写，会破坏盘上数据。\n"
                "      本工具只允许它在镜像介质上运行（真盘用卷内文件级子命令）。\n");
        return 2;
    }
    if (sectors == 0u) {
        fprintf(stderr, "media-bulk: mib 必须 > 0\n");
        return 2;
    }
    if (at_lba + sectors > v->uctx.capacity_sectors) {
        fprintf(stderr, "media-bulk: 越界（at_lba=%llu + %llu > 介质 %llu 扇区）\n",
                (unsigned long long)at_lba, (unsigned long long)sectors,
                (unsigned long long)v->uctx.capacity_sectors);
        return 2;
    }
    wbuf = (uint8_t *)malloc((size_t)chunk_sectors * USE_SECTOR);
    rbuf = (uint8_t *)malloc((size_t)chunk_sectors * USE_SECTOR);
    blocks = (uint32_t)(sectors / chunk_sectors);
    if (sectors % chunk_sectors != 0u) { blocks += 1u; }
    wcrc = (uint32_t *)malloc(sizeof(uint32_t) * (blocks != 0u ? blocks : 1u));
    if (wbuf == NULL || rbuf == NULL || wcrc == NULL) {
        free(wbuf); free(rbuf); free(wcrc);
        return 1;
    }
    printf("=== media-bulk（**介质级**，非文件级）===\n");
    printf("medium: at_lba=%llu  mib=%u  sectors=%llu  chunk=%u\n",
           (unsigned long long)at_lba, (unsigned)mib,
           (unsigned long long)sectors, (unsigned)chunk_sectors);

    /* —— 写 —— */
    for (i = 0u; i < blocks; i++) {
        uint64_t lba = at_lba + (uint64_t)i * chunk_sectors;
        uint64_t left = sectors - (uint64_t)i * chunk_sectors;
        uint32_t n = (left < chunk_sectors) ? (uint32_t)left : chunk_sectors;
        uint32_t d = 0u, to = 0u;
        pat_fill(wbuf, (uint64_t)n * USE_SECTOR, 0x5A5A0000u + i);
        wcrc[i] = stfs_sp_crc32c(wbuf, (size_t)n * USE_SECTOR);
        rc = v->mdev.write_sectors(&v->mdev, lba, n, wbuf,
                                   STFS_SAFEPATH_IO_TIMEOUT_MS, &d, &to);
        if (rc != STFS_OK || d != n) {
            fprintf(stderr, "写失败 @LBA %llu：rc=%d (%s) done=%u/%u timed_out=%u\n",
                    (unsigned long long)lba, (int)rc, rc_name(rc), (unsigned)d, (unsigned)n,
                    (unsigned)to);
            bad = 1;
            goto finish;
        }
        done += (uint64_t)d;
    }
    printf("write:  %llu sectors (%llu MiB) OK\n",
           (unsigned long long)done, (unsigned long long)(done * USE_SECTOR / (1024u * 1024u)));

    /* —— 读回 + 逐字节 + CRC32C —— */
    for (i = 0u; i < blocks; i++) {
        uint64_t lba = at_lba + (uint64_t)i * chunk_sectors;
        uint64_t left = sectors - (uint64_t)i * chunk_sectors;
        uint32_t n = (left < chunk_sectors) ? (uint32_t)left : chunk_sectors;
        uint32_t d = 0u, to = 0u;
        pat_fill(wbuf, (uint64_t)n * USE_SECTOR, 0x5A5A0000u + i);
        rc = v->mdev.read_sectors(&v->mdev, lba, n, rbuf,
                                  STFS_SAFEPATH_IO_TIMEOUT_MS, &d, &to);
        if (rc != STFS_OK || d != n) {
            fprintf(stderr, "读失败 @LBA %llu：rc=%d (%s) done=%u/%u\n",
                    (unsigned long long)lba, (int)rc, rc_name(rc), (unsigned)d, (unsigned)n);
            bad = 1;
            goto finish;
        }
        crc_w = wcrc[i];
        crc_r = stfs_sp_crc32c(rbuf, (size_t)n * USE_SECTOR);
        if (crc_w != crc_r) {
            fprintf(stderr, "CRC 不符 @块 %u（LBA %llu）：写 0x%08X 读 0x%08X\n",
                    (unsigned)i, (unsigned long long)lba, (unsigned)crc_w, (unsigned)crc_r);
            bad = 1;
        } else if (memcmp(wbuf, rbuf, (size_t)n * USE_SECTOR) != 0) {
            fprintf(stderr, "逐字节不符 @块 %u（LBA %llu）\n", (unsigned)i,
                    (unsigned long long)lba);
            bad = 1;
        }
        if (bad != 0) { goto finish; }
    }
    printf("readback: %u 块全部 CRC32C + 逐字节 MATCH（%llu MiB）\n",
           (unsigned)blocks, (unsigned long long)(sectors * USE_SECTOR / (1024u * 1024u)));
finish:
    printf("media_bulk_result: %s\n", bad ? "PROBLEM" : "OK");
    free(wbuf); free(rbuf); free(wcrc);
    return bad;
}

/* ==========================================================================
 * 流式子命令：**内存有界**的文件级读写 + 物理连续段数度量
 *
 * 为什么必须流式：真实结构文件（`alpine-virt-3.24.2-x86_64.iso` = 66 MB）远超本工具
 * 原先的宿主缓冲上限（`USE_FILE_MAX_BYTES`）。这里把"文件大小"和"宿主内存"解耦：
 * 每次只向 40 提交/读回 `USE_STREAM_CHUNK` 字节，**定长单缓冲**、随文件增长不增长。
 * 峰值宿主内存 = 1 × chunk（外加 40 侧既有的定长栈缓冲与 2 KiB `obj_scratch`）。
 *
 * 代价（如实写明）：每次 `stfs_meta_file_write` 都触发 40 的**整链重新布局**
 * （`file_data_relayout`：读旧内容 + 覆盖写 → 新链 → 提交后释放旧链），故总搬运量是
 * O(段数 × 文件大小)。这是包 40 的既有语义，本工具**不绕过**它。
 * ========================================================================== */

/** 每次提交/读回的字节数 = 峰值宿主缓冲（8 MiB）。 */
#define USE_STREAM_CHUNK (8u * 1024u * 1024u)

/**
 * `putfile <path> <hostfile> [--offset O] [--len N]`：**流式**把宿主文件写进 StFS。
 * `--len N` 取宿主文件 N 字节（默认从头）；`--src-offset S` 指定**从源的第 S 字节开始取** ✓；
 * `--offset O` 写到文件逻辑偏移 O（覆盖/追加/空洞）。⇒ **续写可表达**：`--src-offset S --offset O --len N` ✓。
 */
static int cmd_putfile(use_vol_t *v, const char *path, const char *hostfile,
                       uint64_t offset, int have_len, uint64_t len)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_file_open_options_t fo;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    uint32_t created = 0u;
    uint8_t *buf;
    FILE *f;
    long hn;
    uint64_t total;
    uint64_t done = 0u;
    uint32_t calls = 0u;
    stfs_status_t rc;
    int bad = 0;
    /* ★进度/阶段归因：用户要能回答“断在数据 / 链 / 落定”，而不是 rc=-1。 */
    const char *stage = "open";
    uint32_t map_links = 0u, map_runs = 0u;
    uint64_t next_rep = 64ull * 1024ull * 1024ull;
    time_t t_start = time(NULL);
    stfs_status_t rc_close = STFS_OK;

    f = fopen(hostfile, "rb");
    if (f == NULL) {
        fprintf(stderr, "打不开宿主文件：%s\n", hostfile);
        return 1;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 1; }
    hn = ftell(f);
    /* ★ --src-offset：从源的第 S 字节开始取 ✓（否则"续写"无法表达 ✗，实测会把每块写成源开头 ✓） */
    if (hn < 0 || (uint64_t)hn < g_src_offset + (have_len != 0 ? len : 0u)) {
        fprintf(stderr, "宿主文件不够长：size=%lld 需要 src_offset=%llu + len=%llu\n",
                (long long)hn, (unsigned long long)g_src_offset, (unsigned long long)len);
        fclose(f);
        return 1;
    }
    if (fseek(f, (long)g_src_offset, SEEK_SET) != 0) { fclose(f); return 1; }
    total = (uint64_t)hn;
    if (have_len != 0 && len < total) { total = len; }

    buf = (uint8_t *)malloc((size_t)USE_STREAM_CHUNK);
    if (buf == NULL) { fclose(f); return 1; }

    rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
    if (rc != STFS_OK) {
        printf("putfile %s: 路径解析失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        free(buf); fclose(f);
        return 1;
    }
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = parent;
    fo.component = leaf;
    fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    fo.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
    memset(&at, 0, sizeof(at));
    rc = stfs_meta_file_open(v->volume, &fo, &h, &at, &created);
    if (rc != STFS_OK) {
        printf("putfile %s: file_open rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        free(buf); fclose(f);
        return 1;
    }
    printf("putfile %-22s src=%s bytes=%llu offset=%llu chunk=%u created=%u size_before=%llu\n",
           path, hostfile, (unsigned long long)total, (unsigned long long)offset,
           (unsigned)USE_STREAM_CHUNK, (unsigned)created,
           (unsigned long long)at.size_bytes);

    stage = "data";
    /* 批大小初值：保守 32 KiB；运行中按**实测速率 × 预算 × 安全系数**动态调整（见进度块）。 */
#ifdef STFS_PIN_BATCH_BYTES
    /* ★ 诊断钉子（仅 -D 下生效，禁止常规构建）：把批大小钉死，用来回答
     *   「第 81 轮的写坏是否与批大小相关」——工具默认会按实测速率**动态调**
     *   io_batch_bytes（[8 KiB, 256 KiB]），所以同一序列两次跑的批大小可能不同，
     *   这正是它表现为 heisenbug 的原因之一。 */
    v->mctx.io_batch_bytes = (uint32_t)(STFS_PIN_BATCH_BYTES);
#else
    /* ★2026-12-03（观测修正）：初值从 32 KiB 改为 **128 KiB**，与**驱动**的策略一致
     *   （驱动侧 STFS_WIN_IO_BATCH_BYTES = 128 KiB）。
     *   改前 32 KiB 是"慢盘保守值"，但速率调整用 time(NULL) 只有 1 秒分辨率 ⇒ 亚秒级写
     *   （镜像上的 16 MiB 就是这样）永远算不出速率、调整器空转 ⇒ 批大小一直停在初值，
     *   于是离线读数**把工具的保守初值当成了实现的上限**（实测 552 次写 vs 驱动的 166 次）。
     *   初值对齐后，离线读数才反映驱动口径；动态调整仍会在长跑时按实测速率下调。 */
    if (g_pin_io_batch == 0u) {
        v->mctx.io_batch_bytes = 128u * 1024u;
    }
#endif
    /* ★2026-12-03（观测）：STFS_IO_BATCH_KB=<n> 把批写预算**钉住**（不做动态调整），
     *   用来量"驱动的 128 KiB 口径"下到底是什么读数（驱动侧 STFS_WIN_IO_BATCH_BYTES=128 KiB）。 */
    {
        const char *bk = getenv("STFS_IO_BATCH_KB");
        if (bk != NULL) {
            unsigned long kb = strtoul(bk, NULL, 10);
            if (kb >= 8u && kb <= 256u) {
                v->mctx.io_batch_bytes = (uint32_t)(kb * 1024u);
                g_pin_io_batch = 1u;
                fprintf(stderr, "[obs] 批写预算钉住 = %lu KiB（STFS_IO_BATCH_KB）\n", kb);
            }
        }
    }
    while (done < total) {
        uint64_t want = total - done;
        uint32_t n;
        stfs_buffer_segment_t seg;
        stfs_write_options_t wo;
        stfs_write_result_t wr;

        if (want > (uint64_t)USE_STREAM_CHUNK) { want = (uint64_t)USE_STREAM_CHUNK; }
        n = (uint32_t)want;
        if (fread(buf, 1u, (size_t)n, f) != (size_t)n) {
            fprintf(stderr, "putfile FAILED at stage=%s rc=%d (%s) last_good_offset=%llu written=%llu allocated_clusters=? map_links=%u elapsed=%lds\n",
                    stage, 1, "host-read", (unsigned long long)(offset + done),
                    (unsigned long long)done, (unsigned)map_links, (long)(time(NULL) - t_start));
            bad = 1;
            break;
        }
        memset(&seg, 0, sizeof(seg));
        seg.offset = 0u;
        seg.length = (uint64_t)n;
        memset(&wo, 0, sizeof(wo));
        wo.struct_size = (uint32_t)sizeof(wo);
        wo.handle = h;
        wo.offset = offset + done;
        wo.base = buf;
        wo.segment_count = 1u;
        wo.mode = 0u;
        wo.preallocate_bytes = 0u;
        wo.sparse = g_sparse;   /* --sparse：全零块记洞、不分配簇（默认 0 = 旧行为） */
        wo.segments = &seg;
        memset(&wr, 0, sizeof(wr));
        wr.struct_size = (uint32_t)sizeof(wr);
        stage = "data";
        if (getenv("STFS_DEBUG_MAPSEG") != NULL && calls < 3u) {
            printf("putfile-trace: write#%u off=%llu len=%u (pre-io)\n",
                   (unsigned)calls, (unsigned long long)(offset + done), (unsigned)n);
        }
        rc = stfs_meta_file_write(v->volume, &wo, &wr);
        calls += 1u;
        if (rc != STFS_OK || wr.bytes_written != (uint64_t)n) {
            fprintf(stderr, "putfile FAILED at stage=%s rc=%d (%s) site=%s last_good_offset=%llu written=%llu allocated_clusters=? map_links=%u elapsed=%lds\n",
                    stage, (int)rc, rc_name(rc), stfs_debug_site, (unsigned long long)(offset + done),
                    (unsigned long long)done, (unsigned)map_links, (long)(time(NULL) - t_start));
            bad = 1;
            break;
        }
        done += (uint64_t)n;
        /* 每 64 MiB 或收尾：一行进度（含 map_links —— 验“映射链 256 run 上限”假设）。 */
        if (done >= next_rep || done == total) {
            uint8_t ext_out[8];
            uint32_t ext_len = (uint32_t)sizeof(ext_out);
            memset(ext_out, 0, sizeof(ext_out));
            if (stfs_meta_file_ioctl(v->volume, h, (uint32_t)STFS_META_IOCTL_FILE_EXTENTS,
                                     NULL, 0u, ext_out, &ext_len) == STFS_OK && ext_len >= 8u) {
                map_runs = use_rd32(ext_out);
                map_links = use_rd32(ext_out + 4u);
            }
            {
                long el = (long)(time(NULL) - t_start);
                if (el <= 0) { el = 1; }
                printf("putfile: %llu MiB / %llu MiB  cluster=%llu  map_links=%u  runs=%u  elapsed=%lds  speed=%.1f MB/s\n",
                       (unsigned long long)(done >> 20), (unsigned long long)(total >> 20),
                       (unsigned long long)(done / 4096u), (unsigned)map_links, (unsigned)map_runs,
                       el, ((double)done / 1048576.0) / (double)el);
            }
            while (next_rep <= done) { next_rep += 64ull * 1024ull * 1024ull; }
        }
        /* ★2026-12-03（观测修正）：批大小调整**每次写都做**，不再挂在"每 64 MiB 打印一次"里面。
         *   改前：16 MiB 的写永远走不到打印分支（done == total 只在最后一次成立）⇒
         *   批大小一直停在初值 32 KiB，实测 552 次写；而驱动侧预算是 128 KiB ⇒ 实际只有 166 次写。
         *   **读数因此长期偏保守**（把工具的初值当成了实现的上限）。调整本身是一次除法，代价可忽略。
         *   budget ≈ rate × 50ms × 0.5，夹在 [8 KiB, 256 KiB]。 */
        if (g_pin_io_batch == 0u) {
            long el3 = (long)(time(NULL) - t_start);
            double rate3 = (el3 > 0) ? ((double)done / 1048576.0) / (double)el3 : 0.0;

            if (rate3 > 0.05) {
                double budget3 = rate3 * 1048576.0 * 0.05 * 0.5;
                if (budget3 < 8192.0) { budget3 = 8192.0; }
                if (budget3 > 262144.0) { budget3 = 262144.0; }
#ifndef STFS_PIN_BATCH_BYTES
                v->mctx.io_batch_bytes = (uint32_t)budget3;
#endif
            }
        }
    }
    stage = "commit";
    rc_close = stfs_meta_file_close(h);
    if (rc_close != STFS_OK && bad == 0) {
        fprintf(stderr, "putfile FAILED at stage=%s rc=%d (%s) site=%s last_good_offset=%llu written=%llu allocated_clusters=? map_links=%u elapsed=%lds\n",
                stage, (int)rc_close, rc_name(rc_close), stfs_debug_site, (unsigned long long)(offset + done),
                (unsigned long long)done, (unsigned)map_links, (long)(time(NULL) - t_start));
        bad = 1;
    }
    /* ★收尾自证：重开只读，读首/末 4 KiB 与源比对；不一致 ⇒ commit_overlap（元数据覆盖数据）。 */
    if (bad == 0) {
        stfs_handle_t h2 = STFS_HANDLE_INVALID;
        stfs_file_attrs_t at2;
        uint8_t *rb = (uint8_t *)malloc(4096u);
        stfs_status_t frc;

        stage = "verify";
        memset(&at2, 0, sizeof(at2));
        frc = (rb == NULL) ? STFS_ERR_INVALID_ARG : file_open_exist(v, parent, leaf, &h2, &at2);
        /*
         * ★最终尺寸期望 = max(旧大小, offset + 写入长度)（覆盖写不缩容；--offset 追加/覆盖都对）。
         *   原实现拿 total（本次长度）当最终大小 ⇒ offset>0 的用例被误判 FAILED（rc=0 却 FAILED）。
         */
        {
            uint64_t wstart = offset;
            uint64_t wend = offset + total;
            uint64_t expect_final = (wend > at.size_bytes) ? wend : at.size_bytes;

            printf("verify_expect=%llu verify_actual=%llu（stage=verify 的独立口径；rc 与自检判决是两套）\n",
                   (unsigned long long)expect_final, (unsigned long long)at2.size_bytes);
            if (frc == STFS_OK && at2.size_bytes == expect_final) {
                uint32_t edge;
                for (edge = 0u; edge < 2u && bad == 0; edge++) {
                    uint64_t off = (edge == 0u) ? wstart
                                                : ((total > 4096ull) ? (wend - 4096ull) : wstart);
                    uint32_t cnt = (uint32_t)((total > 4096ull) ? 4096ull : total);
                uint8_t src[4096];
                stfs_buffer_segment_t sg;
                stfs_read_options_t ro;
                stfs_read_result_t rr;
                memset(rb, 0, 4096u);
                memset(&sg, 0, sizeof(sg));
                sg.length = (uint64_t)cnt;
                memset(&ro, 0, sizeof(ro));
                ro.struct_size = (uint32_t)sizeof(ro);
                ro.handle = h2;
                ro.offset = off;
                ro.base = rb;
                ro.segment_count = 1u;
                ro.segments = &sg;
                ro.allow_partial = 1u;
                memset(&rr, 0, sizeof(rr));
                rr.struct_size = (uint32_t)sizeof(rr);
                if (stfs_meta_file_read(v->volume, &ro, &rr) != STFS_OK || rr.bytes_read != (uint64_t)cnt) {
                    printf("putfile FAILED at stage=%s rc=%d (%s) edge=%s unable_to_read_back\n",
                           stage, 1, "readback", (edge == 0u) ? "head" : "tail");
                    bad = 1;
                    break;
                }
                if (fseek(f, (long)(g_src_offset + (off - wstart)), SEEK_SET) != 0 ||
                    fread(src, 1u, (size_t)cnt, f) != (size_t)cnt ||
                    memcmp(src, rb, (size_t)cnt) != 0) {
                    printf("putfile FAILED at stage=%s rc=%d (%s) edge=%s commit_overlap\n",
                           stage, 3, "data-overwritten", (edge == 0u) ? "head" : "tail");
                    bad = 1;
                }
            }
            } else {
                printf("putfile FAILED at stage=%s rc=%d (%s) size_after=%llu expected=%llu\n",
                       stage, (int)frc, rc_name(frc), (unsigned long long)at2.size_bytes,
                       (unsigned long long)expect_final);
                bad = 1;
            }
        }
        if (h2 != STFS_HANDLE_INVALID) { use_close_file(h2); }
        free(rb);
    }
    free(buf);
    fclose(f);
    if (g_dbg_io != 0) {
        printf("io_debug: writes=%llu wbytes=%llu reads=%llu rbytes=%llu\n",
               (unsigned long long)g_dbg_wr, (unsigned long long)g_dbg_wbytes,
               (unsigned long long)g_dbg_rd, (unsigned long long)g_dbg_rbytes);
    }
    if (getenv("STFS_DEBUG_MAPSEG") != NULL) {
        printf("append: mn=%u n_new=%u nseg=%u nn=%u applied=%u\n",
               stfs_debug_append_mn, stfs_debug_append_nnew, stfs_debug_append_nseg,
               stfs_debug_append_nn, stfs_debug_append_applied);
        printf("mapseg: n=%u branch=%s site=%s\n",
               stfs_debug_mapseg_n, (stfs_debug_mapseg_branch != 0u) ? "arena" : "stack", stfs_debug_site);
    }
    use_print_inv8(v, "after-putfile");
    if (bad == 0) {
        printf("io_attr: cluster_read=%u/%uB range=%u/%uB init=%u/%uB\n",
           stfs_debug_rd_cluster_calls, stfs_debug_rd_cluster_bytes,
           stfs_debug_rd_range_calls, stfs_debug_rd_range_bytes,
           stfs_debug_rd_init_calls, stfs_debug_rd_init_bytes);
        printf("putfile_result: OK  written=%llu in %u call(s)  map_links=%u runs=%u  (峰值宿主缓冲 = 1×%u B)\n",
               (unsigned long long)done, (unsigned)calls, (unsigned)map_links, (unsigned)map_runs,
               (unsigned)USE_STREAM_CHUNK);
    } else {
        printf("putfile_result: PROBLEM  written=%llu / %llu after %u call(s) map_links=%u\n",
               (unsigned long long)done, (unsigned long long)total, (unsigned)calls,
               (unsigned)map_links);
    }
    return bad;
}

/* cmd_* 共用的「解析路径 → 找目录项 → 拒绝目录 → 打开已存在文件」样板（getfile /
 * extents / truncate / compact 原先各抄一份，4 份只差命令名与目录那句）。失败时按 label
 * 打印与改前逐字一致的诊断并返回 1；成功返回 0（parent/leaf/h/at 按出参回填）。
 * dir_note 接在「是目录」后面（3 个命令是「，不是文件」，compact 有自己那句）。 */
static int use_open_file_arg(use_vol_t *v, const char *label, const char *path,
                             const char *dir_note,
                             stfs_handle_t *out_parent, char *leaf, uint32_t leaf_cap,
                             stfs_handle_t *out_h, stfs_file_attrs_t *out_at)
{
    stfs_dir_entry_t ent;
    stfs_status_t rc;

    rc = path_resolve(v, path, out_parent, leaf, leaf_cap);
    if (rc != STFS_OK) {
        printf("%s %s: 路径解析失败 rc=%d (%s)\n", label, path, (int)rc, rc_name(rc));
        return 1;
    }
    memset(&ent, 0, sizeof(ent));
    rc = dir_find(v, *out_parent, leaf, &ent, NULL, 0u);
    if (rc != STFS_OK) {
        printf("%s %s: 未找到 rc=%d (%s)\n", label, path, (int)rc, rc_name(rc));
        return 1;
    }
    if (ent.class_ == 1u) {
        printf("%s %s: 是目录%s\n", label, path, dir_note);
        return 1;
    }
    memset(out_at, 0, sizeof(*out_at));
    rc = file_open_exist(v, *out_parent, leaf, out_h, out_at);
    if (rc != STFS_OK) {
        printf("  file_open            : rc=%d (%s)\n", (int)rc, rc_name(rc));
        return 1;
    }
    return 0;
}

/**
 * `getfile <path> <hostfile> [--offset O] [--len N]`：**流式**读回（走**公开面**
 * `stfs_meta_file_read`，每次 ≤ chunk，`allow_partial=1` 允许 POSIX 短读）。
 * 落盘后由宿主侧 `sha256` 与原文件独立对拍 —— 这是"端到端"的判据。
 */
static int cmd_getfile(use_vol_t *v, const char *path, const char *hostfile,
                       uint64_t offset, int have_len, uint64_t len)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    uint8_t *buf;
    FILE *f;
    uint64_t n;
    uint64_t avail;
    uint64_t done = 0u;
    uint32_t calls = 0u;
    stfs_status_t rc;
    stfs_status_t first_rc = STFS_OK;
    int bad = 0;
    uint32_t clamped = 0u;       /* ★#24-B3：--len 越过 EOF ⇒ 夹到 EOF 并**如实标注** */
    uint64_t req_len = 0ull;

    if (use_open_file_arg(v, "getfile", path, "，不是文件", &parent, leaf,
                          (uint32_t)sizeof(leaf), &h, &at) != 0) {
        return 1;
    }
    n = at.size_bytes;
    printf("getfile %-22s dst=%s size=%llu offset=%llu chunk=%u\n",
           path, hostfile, (unsigned long long)n, (unsigned long long)offset,
           (unsigned)USE_STREAM_CHUNK);

    if (offset >= n) {
        avail = 0u;
    } else {
        avail = n - offset;
    }
    /*
     * ★#24-B3：夹取本身是对的（读到文件末尾不是错误），但**摘要必须写明夹过**：
     *   改前 `--len 999999` 对 4096 B 的文件只写出 4096 B 却报 "OK wrote=4096"，
     *   调用方按 --len 的语义核对时无从知道"拿少了"。
     *   只有真的夹过才打 clamped（未夹时**不出现**该字段）。
     */
    if (have_len != 0) {
        if (len < avail) {
            avail = len;
        } else if (len > avail) {
            clamped = 1u;
            req_len = len;
        }
    }

    buf = (uint8_t *)malloc((size_t)USE_STREAM_CHUNK);
    if (buf == NULL) { use_close_file(h); return 1; }
    f = fopen(hostfile, "wb");
    if (f == NULL) {
        fprintf(stderr, "打不开输出文件：%s\n", hostfile);
        free(buf); use_close_file(h);
        return 1;
    }
    while (done < avail) {
        uint64_t want = avail - done;
        uint32_t n_want;
        stfs_buffer_segment_t seg;
        stfs_read_options_t ro;
        stfs_read_result_t rr;

        if (want > (uint64_t)USE_STREAM_CHUNK) { want = (uint64_t)USE_STREAM_CHUNK; }
        n_want = (uint32_t)want;
        memset(buf, 0, (size_t)n_want);
        memset(&seg, 0, sizeof(seg));
        seg.offset = 0u;
        seg.length = (uint64_t)n_want;
        memset(&ro, 0, sizeof(ro));
        ro.struct_size = (uint32_t)sizeof(ro);
        ro.handle = h;
        ro.offset = offset + done;
        ro.base = buf;
        ro.segment_count = 1u;
        ro.segments = &seg;
        ro.allow_partial = 1u;
        memset(&rr, 0, sizeof(rr));
        rr.struct_size = (uint32_t)sizeof(rr);
        rc = stfs_meta_file_read(v->volume, &ro, &rr);
        calls += 1u;
        if (calls == 1u) { first_rc = rc; }
        if (rc != STFS_OK) {
            fprintf(stderr, "getfile: file_read @%llu rc=%d (%s)\n",
                    (unsigned long long)(offset + done), (int)rc, rc_name(rc));
            bad = 1;
            break;
        }
        if (rr.bytes_read == 0u) {
            fprintf(stderr, "getfile: file_read @%llu 短读为 0（链短于权威尺寸？）\n",
                    (unsigned long long)(offset + done));
            bad = 1;
            break;
        }
        if (fwrite(buf, 1u, (size_t)rr.bytes_read, f) != (size_t)rr.bytes_read) {
            fprintf(stderr, "getfile: 写宿主文件失败 @%llu\n", (unsigned long long)done);
            bad = 1;
            break;
        }
        done += rr.bytes_read;
    }
    use_close_file(h);
    free(buf);
    if (fclose(f) != 0) { bad = 1; }
    printf("  file_read(公开面)    : 首次 rc=%d (%s)  bytes_read_total=%llu / %llu  calls=%u\n",
           (int)first_rc, rc_name(first_rc), (unsigned long long)done,
           (unsigned long long)avail, (unsigned)calls);
    {
        char clamp_note[96];

        clamp_note[0] = '\0';
        if (clamped != 0u) {
            (void)snprintf(clamp_note, sizeof(clamp_note),
                           "  clamped=1 (req=%llu actual=%llu)",
                           (unsigned long long)req_len, (unsigned long long)done);
        }
        printf("getfile_result: %s  wrote=%llu B to %s%s\n", bad ? "PROBLEM" : "OK",
               (unsigned long long)done, hostfile, clamp_note);
    }
    return bad;
}

/**
 * `extents <path>`：**只读**度量一个文件的**物理连续段数**（`STFS_META_IOCTL_FILE_EXTENTS`）。
 *
 * 语义（包 40 `meta.h` 的 code 注释）：`runs` = 物理连续段数，`block_count` = 链长。
 * 空文件 ⇒ 0/0；载荷内布局 ⇒ 1/1；独立簇块链 ⇒ 按"下一块簇号是否紧邻"累计。
 * 本命令**零写**（只读挂载）。
 */
static int cmd_extents(use_vol_t *v, const char *path)
{
    stfs_volume_info_t info;
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    /* 摘要 8 B + 每段 16 B；给到 256 段（与 40 的 FILE_CHAIN_MAX_SEGS 同量级）。
     * 容量不够时 40 会**只写摘要**，所以这里给大不会改变旧行为。 */
    #define STFS_EXTENT_RUN_BYTES_TOOL 16u
    uint8_t out[8 + 16 * 256];
    uint32_t out_len = (uint32_t)sizeof(out);
    uint32_t runs = 0u, blocks = 0u;
    stfs_status_t rc;

    printf("=== extents（只读，**零写**）===\n");
    rc = vol_mount(v, 1u, 1u, &info);
    rc_print("mount(read-only)", rc);
    if (rc != STFS_OK) {
        return 1;
    }
    if (use_open_file_arg(v, "extents", path, "，不是文件", &parent, leaf,
                          (uint32_t)sizeof(leaf), &h, &at) != 0) {
        return 1;
    }
    memset(out, 0, sizeof(out));
    rc = stfs_meta_file_ioctl(v->volume, h, (uint32_t)STFS_META_IOCTL_FILE_EXTENTS,
                              NULL, 0u, out, &out_len);
    if (rc == STFS_OK && out_len >= 8u) {
        runs = use_rd32(out);
        blocks = use_rd32(out + 4u);
    }
    use_close_file(h);
    printf("extents %-22s size=%llu  rc=%d (%s)  runs=%u  block_count=%u\n",
           path, (unsigned long long)at.size_bytes, (int)rc, rc_name(rc),
           (unsigned)runs, (unsigned)blocks);
    /* 加性：容量允许时 40 会在摘要后追加每段 (start_lba, count)；停在摘要就不打。 */
    if (rc == STFS_OK && runs != 0u && out_len >= 8u + 16u * runs) {
        uint32_t ri = 0u;

        for (ri = 0u; ri < runs; ri++) {
            const uint8_t *rp = out + 8u + (size_t)ri * 16u;
            uint64_t rlba = (uint64_t)use_rd32(rp) | ((uint64_t)use_rd32(rp + 4u) << 32);
            uint32_t rcnt = use_rd32(rp + 8u);

            printf("  run[%u]: start_lba=%llu count=%u\n",
                   (unsigned)ri, (unsigned long long)rlba, (unsigned)rcnt);
        }
    }
    /* 机器可读行（供脚本抓取；见 tools/iso_e2e.py） */
    printf("extents_result: %s size=%llu runs=%u blocks=%u\n",
           (rc == STFS_OK) ? "OK" : "FAILED", (unsigned long long)at.size_bytes,
           (unsigned)runs, (unsigned)blocks);
    return (rc == STFS_OK) ? 0 : 1;
}

/** `truncate <path> <bytes>`：截断到 `bytes`（缩/扩同一路径；扩的部分补 0）。 */
static int cmd_truncate(use_vol_t *v, const char *path, uint64_t size)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    stfs_subject_t affected[8];
    uint32_t ac = 8u;
    stfs_status_t rc;

    if (use_open_file_arg(v, "truncate", path, "，不是文件", &parent, leaf,
                          (uint32_t)sizeof(leaf), &h, &at) != 0) {
        return 1;
    }
    memset(affected, 0, sizeof(affected));
    rc = stfs_meta_file_truncate(v->volume, h, size, affected, &ac);
    printf("truncate %-22s size %llu -> %llu  rc=%d (%s) affected=%u\n",
           path, (unsigned long long)at.size_bytes, (unsigned long long)size,
           (int)rc, rc_name(rc), (unsigned)ac);
    use_close_file(h);
    /* ★假成功修复：truncate 之后**立即 stat 回读实际大小**；不是目标值 ⇒ 非 0 返回并明确报错。 */
    {
        stfs_handle_t h2 = STFS_HANDLE_INVALID;
        stfs_file_attrs_t at2;
        stfs_status_t rc2;

        memset(&at2, 0, sizeof(at2));
        rc2 = file_open_exist(v, parent, leaf, &h2, &at2);
        if (rc2 == STFS_OK) { use_close_file(h2); }
        printf("truncate_verify: target=%llu actual=%llu %s\n",
               (unsigned long long)size, (unsigned long long)at2.size_bytes,
               (rc2 == STFS_OK && at2.size_bytes == size) ? "OK" : "FAILED");
        if (rc == STFS_OK && (rc2 != STFS_OK || at2.size_bytes != size)) {
            printf("truncate %s: **报成功但回读大小不符**（target=%llu actual=%llu）⇒ 判失败\n",
                   path, (unsigned long long)size, (unsigned long long)at2.size_bytes);
            return 2;
        }
    }
    return (rc == STFS_OK) ? 0 : 1;
}

/* ---------------------------------------------------------------- T15：50 日志触发面（recover/checkpoint/reclaim/compact） *
 *
 * 出处：起流文件 §4.2 —— verify/api-coverage.md 声称检查点/恢复面"已具备/已接线"，
 * 但 stfs_use 里**零触发面**（stfs_journal_ 命中 0）。本节把 50 的公开面
 * （journal.h）接到设备承载模式上，每个子命令给 **rc + 关键输出**。
 *
 * 既有姿势复用 tools/stfs_image.c 的 img_journal_open()（同源纪律：不发明第二份接线）：
 * 日志上下文**借用**本工具的 40 上下文与同一份存储配置；root=0 ⇒ 从总账取
 * （恢复探测报告把"用了哪份总账、为什么"如实带上来）。
 *
 * **盘上事实（d0_mkfs 介质）**：D0 格式化只在总账登记 root_log_cluster=2，
 * **不写**日志头记录（stfs_image format 才写）⇒ 首棵日志树由**首次 checkpoint**
 * 建立（root_head: ABSENT → initialized，如实打印）。recover 是只读命令，
 * 遇到 ABSENT 如实报告而不落盘。
 */

/** 在已挂载卷上打开 50 日志层（仿 stfs_image.c 的 img_journal_open）。 */
static stfs_status_t use_journal_open(use_vol_t *v, stfs_journal_context_t *jctx,
                                      uint8_t *scratch, uint32_t scratch_bytes,
                                      uint32_t read_only)
{
    stfs_journal_open_options_t o;

    memset(jctx, 0, sizeof(*jctx));
    jctx->struct_size = (uint32_t)sizeof(*jctx);
    jctx->meta = &v->mctx;             /* 借用 40 上下文：总账探测只读事实链 */
    jctx->storage = v->mctx.storage;   /* 复用同一份存储配置（safe/scratch/cache） */
    jctx->scratch = scratch;
    jctx->scratch_bytes = scratch_bytes;
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = v->cluster_size;
    o.root_cluster = 0u;               /* 0 = 从总账取（来源在 recovery 报告里可见） */
    o.consent_degrade = 1u;            /* 降级须**显式同意**且报告可见（纪律三） */
    o.meta_handle = v->volume;
    o.flags = (read_only != 0u) ? STFS_JOURNAL_OPEN_READ_ONLY : 0u;
    /* ★2026-12-03（C3 回退证明）：STFS_NO_JOURNAL_ROLL=1 ⇒ 关掉翻新，逐字回到旧行为
     *   （entry_count 只增不减 ⇒ 满后永久 -90）。 */
    if (getenv("STFS_NO_JOURNAL_ROLL") != NULL) {
        o.flags |= STFS_JOURNAL_OPEN_NO_ROLL_GENERATION;
        fprintf(stderr, "[obs] 日志区翻新已关（STFS_NO_JOURNAL_ROLL=1）\n");
    }
    return stfs_journal_open(jctx, &o);
}

/** 根日志区头记录**存在性**探测（只读）：读出 ⇒ 树存在；读不出 ⇒ 如实带回 rc。 */
static stfs_status_t use_journal_root_head(stfs_journal_context_t *jctx,
                                           stfs_journal_head_prefix_t *out_prefix)
{
    return stfs_journal_head_read(jctx, jctx->root_cluster,
                                  jctx->scratch + STFS_JOURNAL_SCRATCH_HEAD_OFF,
                                  jctx->payload_bytes, out_prefix);
}

/* ---------------------------------------------------------------- R-b：接线本体（宿主编排） */

/** 挂上日志桥：开日志层 → 根头缺则首建 → 绑定 + 注册提交点回调。 */
static stfs_status_t wire_attach(use_vol_t *v)
{
    stfs_journal_head_prefix_t hp;
    uint8_t *headbuf;
    uint32_t payload = v->cluster_size - 8u;
    stfs_status_t rc;

    g_wire_active = 0u;
    free(g_wire_scratch);
    g_wire_scratch = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(payload));
    headbuf = (uint8_t *)malloc(payload);
    if (g_wire_scratch == NULL || headbuf == NULL) {
        free(headbuf);
        return STFS_ERR_NO_SPACE;
    }
    memset(&g_wire_jctx, 0, sizeof(g_wire_jctx));
    rc = use_journal_open(v, &g_wire_jctx, g_wire_scratch,
                          STFS_JOURNAL_SCRATCH_BYTES(payload), 0u);
    if (rc != STFS_OK) {
        free(headbuf);
        return rc;
    }
    rc = use_journal_root_head(&g_wire_jctx, &hp);
    if (rc != STFS_OK) {
        stfs_journal_head_init_options_t init;

        /* 根日志区**首建**（与 checkpoint 同源：D0 只在总账登记 root_log_cluster=2；
         * 根区占 2 簇 ⇒ 跨文件的簇 4 不与之重叠，见 defrag-journal 的同一约定）。
         * ［演进注（2026-10-10，mkfs 日志区批次）：现况已变——`d0_mkfs` 自本批次起写入空日志
         *  区头，故本「首建」在 `d0_mkfs` 产出卷上**已不可达**；仅为 `--no-journal` 卷与旧卷
         *  保留。上句原文一字未改，只在此就近追加。］ */
        memset(&init, 0, sizeof(init));
        init.struct_size = (uint32_t)sizeof(init);
        init.layer = STFS_JOURNAL_LAYER_TOP;
        init.folder_id = 1u;
        init.parent_folder_id = 0u;
        init.parent_slot = 0u;
        init.log_clusters = 2u;
        init.entry_area_clusters = 1u;
        init.data_cluster = 0u;
        init.data_clusters = 1u;
        init.generation = 1u;
        memset(headbuf, 0, (size_t)payload);
        rc = stfs_journal_head_init(headbuf, payload, &init);
        if (rc == STFS_OK) {
            rc = stfs_journal_head_write(&g_wire_jctx, g_wire_jctx.root_cluster,
                                         headbuf, payload);
        }
        if (rc != STFS_OK) {
            free(headbuf);
            return rc;
        }
        printf("journal_wire: root_head ABSENT → 首建根日志区（簇 %u 起，2 簇）\n",
               (unsigned)g_wire_jctx.root_cluster);
        g_wire_before = 0u;
    } else {
        g_wire_before = hp.entry_count;
    }
    free(headbuf);
    rc = stfs_meta_journal_bind(v->volume, &g_wire_jctx, (uint32_t)sizeof(g_wire_jctx));
    if (rc == STFS_OK) {
        rc = stfs_meta_journal_set_commit_hook(v->volume, stfs_journal_wire_meta_commit, NULL);
    }
    if (rc != STFS_OK) {
        return rc;
    }
    g_wire_active = 1u;
    printf("journal_wire: on  bound=%u hook=stfs_journal_wire_meta_commit root_cluster=%u "
           "entries_before=%u\n",
           (unsigned)sizeof(g_wire_jctx), (unsigned)g_wire_jctx.root_cluster,
           (unsigned)g_wire_before);
    return STFS_OK;
}

/** 报账 + 摘桥（**任何**退出路径都经此，保证"接线后来真的落了条目"可观测）。 */
static void wire_detach(use_vol_t *v)
{
    stfs_journal_head_prefix_t hp;

    if (g_wire_active == 0u) {
        return;
    }
    if (stfs_meta_journal_set_commit_hook(v->volume, NULL, NULL) == STFS_OK) {
        (void)stfs_meta_journal_bind(v->volume, NULL, 0u);
    }
    if (use_journal_root_head(&g_wire_jctx, &hp) == STFS_OK) {
        /* ★2026-12-03：日志区会在检查点完成时**翻新**（entry_count 归零、generation+1），
         *   所以 entries_after 可能**小于** entries_before。此时 appended 不能按无符号相减算
         *   （会得到 4294967033 这种回绕值，读起来像故障）。翻新时如实标注。 */
        if (hp.entry_count >= g_wire_before) {
            printf("journal_wire_result: entries_before=%u entries_after=%u appended=%u "
                   "generation=%llu log_cluster=%u\n",
                   (unsigned)g_wire_before, (unsigned)hp.entry_count,
                   (unsigned)(hp.entry_count - g_wire_before),
                   (unsigned long long)hp.generation,
                   (unsigned)g_wire_jctx.root_cluster);
        } else {
            printf("journal_wire_result: entries_before=%u entries_after=%u "
                   "generation=%llu ROLLED（检查点完成时日志区翻新：计数归零、世代+1） "
                   "log_cluster=%u\n",
                   (unsigned)g_wire_before, (unsigned)hp.entry_count,
                   (unsigned long long)hp.generation,
                   (unsigned)g_wire_jctx.root_cluster);
        }
    } else {
        printf("journal_wire_result: 根日志区读不回（如实报，不猜条目数）\n");
    }
    printf("  （读回权威计数请另跑：checkpoint ⇒ entries_total / recover ⇒ entries_seen）\n");
    g_wire_active = 0u;
    free(g_wire_scratch);
    g_wire_scratch = NULL;
}

/** recover：**只读**（零写）。总账来源探测（AC-50.9）→ 树自洽（AC-50.8）→ 重放计时（AC-50.10）。 */
static int cmd_recover(use_vol_t *v)
{
    stfs_volume_info_t info;
    stfs_journal_context_t jctx;
    stfs_journal_probe_options_t po;
    stfs_journal_recovery_report_t rep;
    stfs_journal_head_prefix_t hp;
    uint8_t *scratch;
    uint32_t payload;
    stfs_status_t rc;
    int bad = 0;

    printf("=== recover（50 恢复探测 + 树自洽 + 重放计时，**零写**）===\n");
    rc = vol_mount(v, 1u, 1u, &info);
    rc_print("mount(read-only)", rc);
    if (rc != STFS_OK) {
        return 1;
    }
    payload = v->cluster_size - 8u;
    scratch = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(payload));
    if (scratch == NULL) {
        fprintf(stderr, "宿主内存不足：日志暂存区（%u B）\n",
                (unsigned)STFS_JOURNAL_SCRATCH_BYTES(payload));
        return 1;
    }

    memset(&po, 0, sizeof(po));
    po.struct_size = (uint32_t)sizeof(po);
    po.consent_degrade = 1u;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_ledger_probe(&v->mctx, &po, &rep);
    rc_print("journal_ledger_probe", rc);
    printf("  recovery: valid=%u source=%s reason=%u degraded=%u copies_differ=%u "
           "root_log_cluster=%u checkpoint_cluster=%u txn_id=%llu\n",
           (unsigned)rep.valid,
           (rep.source == STFS_JOURNAL_SOURCE_PRIMARY) ? "PRIMARY" : "SECONDARY",
           (unsigned)rep.reason, (unsigned)rep.degraded, (unsigned)rep.copies_differ,
           (unsigned)rep.root_log_cluster, (unsigned)rep.checkpoint_cluster,
           (unsigned long long)rep.txn_id);
    if (rc != STFS_OK || rep.valid != 1u) {
        bad = 1;
    }

    rc = use_journal_open(v, &jctx, scratch, STFS_JOURNAL_SCRATCH_BYTES(payload), 1u);
    rc_print("journal_open(read-only)", rc);
    if (rc != STFS_OK) {
        bad = 1;
    } else {
        printf("  journal: root_cluster=%u payload=%u\n",
               (unsigned)jctx.root_cluster, (unsigned)jctx.payload_bytes);
        rc = use_journal_root_head(&jctx, &hp);
        if (rc != STFS_OK) {
            /* 根头读不出 = 日志树**从未建立**（d0_mkfs 只登记总账指针）。这是事实不是损坏：
             * 无日志 ⇒ 无待重放条目。如实报告 ABSENT，不假装自洽。 */
            printf("  journal_tree: ABSENT（根头记录读不出 rc=%d (%s)；"
                   "该介质尚未建日志树 ⇒ 无待恢复日志）\n", (int)rc, rc_name(rc));
            printf("recover_result: %s tree=ABSENT source=%s\n",
                   (bad == 0) ? "OK" : "PROBLEM",
                   (rep.source == STFS_JOURNAL_SOURCE_PRIMARY) ? "PRIMARY" : "SECONDARY");
        } else {
            stfs_tree_report_t trep;
            stfs_replay_timing_t tim;

            printf("  root_head: present（layer=%u folder_id=%u generation=%llu entries=%u）\n",
                   (unsigned)hp.layer, (unsigned)hp.folder_id,
                   (unsigned long long)hp.generation, (unsigned)hp.entry_count);
            memset(&trep, 0, sizeof(trep));
            trep.struct_size = (uint32_t)sizeof(trep);
            rc = stfs_journal_tree_consistent(&jctx, &trep);
            rc_print("tree_consistent", rc);
            printf("  tree: consistent=%u nodes=%u links=%u dangling=%u cycles=%u "
                   "gen_regress=%u entries=%u bad_cluster=%u\n",
                   (unsigned)trep.consistent, (unsigned)trep.nodes, (unsigned)trep.links,
                   (unsigned)trep.dangling, (unsigned)trep.cycles,
                   (unsigned)trep.generation_regress, (unsigned)trep.entry_count,
                   (unsigned)trep.bad_cluster);
            if (rc != STFS_OK || trep.consistent != 1u) {
                bad = 1;
            }
            memset(&tim, 0, sizeof(tim));
            tim.struct_size = (uint32_t)sizeof(tim);
            rc = stfs_journal_replay_timed(&jctx, &tim);
            rc_print("replay_timed", rc);
            printf("  replay: entries_seen=%u replayed=%u rejected=%u nodes=%u tree_ok=%u "
                   "generation=%llu\n",
                   (unsigned)tim.entries_seen, (unsigned)tim.entries_replayed,
                   (unsigned)tim.entries_rejected, (unsigned)tim.nodes,
                   (unsigned)tim.tree_ok, (unsigned long long)tim.generation);
            if (rc != STFS_OK || tim.tree_ok != 1u) {
                bad = 1;
            }
            printf("recover_result: %s tree=PRESENT consistent=%u replayed=%u\n",
                   (bad == 0) ? "OK" : "PROBLEM",
                   (unsigned)trep.consistent, (unsigned)tim.entries_replayed);
        }
        stfs_journal_close(&jctx);
    }
    free(scratch);
    return bad;
}

/** 抢救拒绝原因的**名字**（包 50 journal.h §8.3 的 `STFS_JOURNAL_RESCUE_REFUSED_*`）。 */
static const char *rescue_refusal_name(uint32_t why)
{
    switch (why) {
    case STFS_JOURNAL_RESCUE_REFUSED_NONE:      return "NONE";
    case STFS_JOURNAL_RESCUE_REFUSED_INPUT:     return "INPUT";
    case STFS_JOURNAL_RESCUE_REFUSED_READ_ONLY: return "READ_ONLY";
    case STFS_JOURNAL_RESCUE_REFUSED_REPAIR:    return "REPAIR";
    case STFS_JOURNAL_RESCUE_REFUSED_PAYLOAD:   return "PAYLOAD";
    case STFS_JOURNAL_RESCUE_REFUSED_ACCOUNTS:  return "ACCOUNTS";
    default:                                    return "OTHER";
    }
}

/** 包 70 状态码的**名字**（只列本命令会遇到的几个；其余如实报号不猜）。 */
static const char *blk_name(stfs_blk_status_t rc)
{
    switch (rc) {
    case STFS_BLK_OK:               return "OK";
    case STFS_BLK_ERR_BADARG:       return "BADARG";
    case STFS_BLK_ERR_NO_FOOTPRINT: return "NO_FOOTPRINT";
    default:                        return "OTHER";
    }
}

/**
 * rescue [--regions N] [--repair] [--payload]：**只读**抢救勘察入口（B10 ③ 的生产消费面）。
 *
 * 立场（与包 50 `journal.h` §8.3 同一口径；本工具**只消费**，不另立判据）：
 *   · 抢救是**只读**的：本命令只读挂载（`vol_mount(v, 1, 1, …)`）＋ 只读日志上下文
 *     （`use_journal_open(..., read_only = 1)`）⇒ 一个字节都不写盘；写意图（`--repair`）
 *     必然拿到 `READ_ONLY`；
 *   · 区域表**来自几何**（所有者是包 30）：`stfs_journal_region_set_from_geometry()`；
 *     它被拒 ⇒ 如实打印拒绝码，**不自己编一份划分**（10-公共约定 §14.4）；
 *   · **坏点跳过 ＋ 记录 ＋ 扫描继续**：由 `stfs_journal_recover_region()` 的既有语义给出
 *     （`lost_node_cluster[]` 逐条点名、`bad_cluster_skips` 是**本次**增量），本命令原样带出；
 *   · **元数据优先**：默认请求就是 `SURVEY + PLANE_METADATA`（元数据面必做且先做）；
 *   · **计数守恒在这里再核一遍**：`nodes_total + nodes_lost == nodes_covered` 且
 *     `links_attributed + links_unattributed == nodes_lost`，不成立即非 0 退出；
 *   · `--payload` 是载荷面：本入口如实 `NOT_SUPPORTED`（载荷语义在 §7.1 的接线面），
 *     但此时 `metadata_done == 1` —— 元数据面**先做完了**，拒绝的是"载荷"，不是"糊弄"。
 */
static int cmd_rescue(use_vol_t *v, uint32_t zones, uint32_t intent, uint32_t planes)
{
    stfs_volume_info_t info;
    stfs_journal_context_t jctx;
    stfs_journal_rescue_request_t req;
    stfs_journal_rescue_report_t rep;
    uint8_t *scratch;
    uint32_t payload;
    uint32_t i;
    stfs_status_t rc;
    int bad = 0;

    printf("=== rescue（50 抢救勘察，**只读**：坏点跳过＋点名 · 元数据优先 · 账目守恒）===\n");
    printf("  请求: intent=%s planes=0x%x regions=%u\n",
           (intent == STFS_JOURNAL_RESCUE_REPAIR) ? "REPAIR(写意图)" : "SURVEY(只读)",
           (unsigned)planes, (unsigned)zones);

    rc = vol_mount(v, 1u, 1u, &info);
    rc_print("mount(read-only)", rc);
    if (rc != STFS_OK) {
        return 1;
    }
    payload = v->cluster_size - 8u;
    scratch = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(payload));
    if (scratch == NULL) {
        fprintf(stderr, "宿主内存不足：日志暂存区（%u B）\n",
                (unsigned)STFS_JOURNAL_SCRATCH_BYTES(payload));
        return 1;
    }

    rc = use_journal_open(v, &jctx, scratch, STFS_JOURNAL_SCRATCH_BYTES(payload), 1u);
    rc_print("journal_open(read-only)", rc);
    if (rc != STFS_OK) {
        free(scratch);
        return 1;
    }
    printf("  journal: root_cluster=%u payload=%u read_only=%u\n",
           (unsigned)jctx.root_cluster, (unsigned)jctx.payload_bytes,
           (unsigned)jctx.read_only);

    rc = stfs_journal_region_set_from_geometry(&jctx, zones);
    rc_print("region_set_from_geometry", rc);
    if (rc != STFS_OK) {
        /* 几何不认这份划分 ⇒ 如实带上（不自己编划分、不静默改片数）。 */
        printf("  regions: 几何拒绝了 %u 片划分（不自己编一份）；勘察将如实报 INPUT 拒绝\n",
               (unsigned)zones);
        bad = 1;
    }

    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.intent = intent;
    req.planes = planes;
    req.region_count = 0u;              /* 0 = 勘察全部已登记区域 */

    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_rescue(&jctx, &req, &rep);
    rc_print("journal_rescue", rc);
    printf("  report: refused=%u refusal=%s read_only=%u metadata_done=%u payload_done=%u "
           "regions_scanned=%u region_count=%u\n",
           (unsigned)rep.refused, rescue_refusal_name(rep.refusal),
           (unsigned)rep.read_only, (unsigned)rep.metadata_done,
           (unsigned)rep.payload_done, (unsigned)rep.regions_scanned,
           (unsigned)rep.region_count);
    printf("  accounts: nodes_total(kept)=%u nodes_lost=%u nodes_covered=%u kept+lost=%u "
           "entries_kept=%u links_lost=%u\n",
           (unsigned)rep.nodes_total, (unsigned)rep.nodes_lost, (unsigned)rep.nodes_covered,
           (unsigned)(rep.nodes_total + rep.nodes_lost), (unsigned)rep.entries_kept,
           (unsigned)rep.links_lost);
    printf("  rollcall: kept=%u lost=%u truncated=%u cross_checked=%u disagree=%u "
           "links_attributed=%u links_unattributed=%u bad_cluster_skips=%u\n",
           (unsigned)rep.kept_rollcall, (unsigned)rep.lost_rollcall,
           (unsigned)rep.rollcall_truncated, (unsigned)rep.accounts_cross_checked,
           (unsigned)rep.accounts_disagree, (unsigned)rep.links_attributed,
           (unsigned)rep.links_unattributed, (unsigned)rep.bad_cluster_skips);

    /* 逐条点名：**就是**那份区域报告里的清单（存活项 + 丢失项），本工具不出第二份。 */
    for (i = 0u; i < rep.account.kept_count && i < (uint32_t)STFS_JOURNAL_REGION_ENTRY_MAX; ++i) {
        printf("  kept[%u]: cluster=%u slot=%u region=%u\n", (unsigned)i,
               (unsigned)rep.account.kept_entry_cluster[i],
               (unsigned)rep.account.kept_entry_slot[i],
               (unsigned)rep.account.kept_entry_region[i]);
    }
    for (i = 0u; i < rep.account.lost_node_count && i < (uint32_t)STFS_JOURNAL_REGION_MAX; ++i) {
        printf("  lost[%u]: cluster=%u（点名：这一片读不出，扫描继续）\n", (unsigned)i,
               (unsigned)rep.account.lost_node_cluster[i]);
    }
    if (rep.account.nodes_lost > rep.account.lost_node_count) {
        printf("  lost_rollcall: 被容量截断（报出 %u 条，实丢 %u 条；截断已自述）\n",
               (unsigned)rep.account.lost_node_count, (unsigned)rep.account.nodes_lost);
    }

    /* 计数守恒：工具侧**再核一遍**（不成立即红；一个数都不当"大致对"）。 */
    if (rep.refused == 0u) {
        if (rep.nodes_total + rep.nodes_lost != rep.nodes_covered) {
            printf("  rescue_conservation: FAILED（kept+lost=%u ≠ covered=%u）\n",
                   (unsigned)(rep.nodes_total + rep.nodes_lost), (unsigned)rep.nodes_covered);
            bad = 1;
        }
        if (rep.links_attributed + rep.links_unattributed != rep.nodes_lost) {
            printf("  rescue_attribution: FAILED（attributed+unattributed=%u ≠ lost=%u）\n",
                   (unsigned)(rep.links_attributed + rep.links_unattributed),
                   (unsigned)rep.nodes_lost);
            bad = 1;
        }
    } else {
        bad = 1;                        /* 被拒绝也是**事实**：非 0 退出，不假装勘察过 */
    }
    if (rc != STFS_OK) {
        bad = 1;
    }
    printf("rescue_result: %s refused=%u refusal=%s metadata_done=%u regions=%u "
           "kept=%u lost=%u covered=%u\n",
           (bad == 0) ? "OK" : "PROBLEM", (unsigned)rep.refused,
           rescue_refusal_name(rep.refusal), (unsigned)rep.metadata_done,
           (unsigned)rep.regions_scanned, (unsigned)rep.nodes_total,
           (unsigned)rep.nodes_lost, (unsigned)rep.nodes_covered);

    stfs_journal_close(&jctx);
    free(scratch);
    return bad;
}

/**
 * footprint [--reset] [--file <id>]：包 70 **脚印内存面**的遥测读取面（**纯内存**：
 * 不读盘不写盘，故 `main()` 在介质硬闸之前分派它——它没有"卷"，逼用户编一个假介质是错的）。
 *
 * 口径（与包 70 `stfs_block_alloc.h` §脚印内存面同一份事实，本工具不另立一份）：
 *   · `count` = 在册条数（环容量 `STFS_DEFRAG_FOOTPRINT_SLOTS` 封顶）；
 *     `total` = **累计成功登记次数** ⇒ 恒有 `total >= count`（环满覆盖旧条目，
 *     但"一共留过多少次脚印"这个事实不许无声丢失）——不成立即非 0 退出；
 *   · `at(i)`：下标 0 = 最旧；越界由包 70 明确报 `NO_FOOTPRINT`（**不是**空条目），
 *     本工具照实打印并计败，绝不把"没有"当"有"；
 *   · `latest_for(file_id)`：按身份从最新往回查；`file_id == 0` 时**不查**——
 *     按身份查"身份未知"的脚印本身不成立（`BADARG`），不是"找不到"；
 *   · `--reset` = 遥测**结清**动作（读一次并清零在册环与累计计数）：宿主每次会话开始时用。
 */
static int cmd_footprint(int do_reset, uint64_t file_id)
{
    uint64_t count = 0u;
    uint64_t total = 0u;
    uint64_t i;
    stfs_blk_status_t rc;
    int bad = 0;

    printf("=== footprint（70 脚印内存面遥测：纯内存，不读盘 / 不写盘）===\n");
    if (do_reset != 0) {
        stfs_defrag_footprint_reset();
        printf("  reset: 已清零（在册条数与累计登记次数一起归零）\n");
    }

    rc = stfs_defrag_footprint_count(&count);
    printf("  footprint_count: rc=%d (%s) count=%llu\n", (int)rc, blk_name(rc),
           (unsigned long long)count);
    if (rc != STFS_BLK_OK) {
        bad = 1;
    }
    rc = stfs_defrag_footprint_total(&total);
    printf("  footprint_total: rc=%d (%s) total=%llu\n", (int)rc, blk_name(rc),
           (unsigned long long)total);
    if (rc != STFS_BLK_OK) {
        bad = 1;
    }
    if (total < count) {
        printf("  footprint_invariant: FAILED（total=%llu < count=%llu；累计不许少于在册）\n",
               (unsigned long long)total, (unsigned long long)count);
        bad = 1;
    }

    for (i = 0u; i < count; ++i) {
        stfs_defrag_footprint_t fp;

        rc = stfs_defrag_footprint_at(i, &fp);
        if (rc != STFS_BLK_OK) {
            printf("  footprint[%llu]: rc=%d (%s) —— 如实报\"没有\"（不当空条目用）\n",
                   (unsigned long long)i, (int)rc, blk_name(rc));
            bad = 1;
            continue;
        }
        printf("  footprint[%llu]: seq=%llu old=%llu new=%llu file=%llu kind=%u clusters=%u\n",
               (unsigned long long)i, (unsigned long long)fp.seq,
               (unsigned long long)fp.old_lba, (unsigned long long)fp.new_lba,
               (unsigned long long)fp.file_id, (unsigned)fp.kind, (unsigned)fp.clusters);
    }

    if (file_id != 0u) {
        stfs_defrag_footprint_t latest;

        rc = stfs_defrag_footprint_latest_for(file_id, &latest);
        printf("  footprint_latest_for(%llu): rc=%d (%s)",
               (unsigned long long)file_id, (int)rc, blk_name(rc));
        if (rc == STFS_BLK_OK) {
            printf(" seq=%llu old=%llu new=%llu kind=%u clusters=%u\n",
                   (unsigned long long)latest.seq, (unsigned long long)latest.old_lba,
                   (unsigned long long)latest.new_lba, (unsigned)latest.kind,
                   (unsigned)latest.clusters);
        } else {
            printf(" —— 在册范围里确实没有该身份的脚印（如实非 0 退出）\n");
            bad = 1;
        }
    } else {
        printf("  footprint_latest_for: 跳过（缺 --file；file_id == 0 按身份查不成立）\n");
    }

    printf("footprint_result: %s count=%llu total=%llu\n", (bad == 0) ? "OK" : "PROBLEM",
           (unsigned long long)count, (unsigned long long)total);
    return bad;
}

/**
 * checkpoint [--interrupt-at N]：50 检查点（AC-50.8 自上而下逐格推进）+ 树自洽。
 * 根日志区未建 ⇒ **首建**（stfs_journal_head_init + head_write，与 stfs_image
 * format 同一段公开面）。--interrupt-at N 注入中断点：第 N 格**不落定**、
 * 命令如实以非 0 退出（中断必须可见，不假装完成）——这是本命令的负对照面。
 * ［演进注（2026-10-10，mkfs 日志区批次）：上列「首建」的**现况**已变——`d0_mkfs` 自本批次
 *   起按 50 布局写入空日志区头（`mk_init_root_journal()`），故在它产出的卷上该分支
 *   **已不可达**；仅为 `--no-journal` 卷与旧卷保留。原句一字未改，只在此就近追加。］
 */
static int cmd_checkpoint(use_vol_t *v, uint32_t interrupt_at)
{
    stfs_journal_context_t jctx;
    stfs_journal_head_prefix_t hp;
    uint8_t *scratch = NULL;
    uint8_t *headbuf = NULL;
    uint32_t payload;
    stfs_status_t rc;
    int bad = 0;
    int interrupted = 0;
    int finished = 0;
    uint32_t steps = 0u;
    uint32_t entries_total = 0u;
    uint32_t guard;

    printf("=== checkpoint（50 检查点：自上而下逐格推进 + 树自洽）===\n");
    payload = v->cluster_size - 8u;
    scratch = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(payload));
    headbuf = (uint8_t *)malloc(payload);
    if (scratch == NULL || headbuf == NULL) {
        fprintf(stderr, "宿主内存不足：日志暂存区\n");
        free(scratch);
        free(headbuf);
        return 1;
    }
    rc = use_journal_open(v, &jctx, scratch, STFS_JOURNAL_SCRATCH_BYTES(payload), 0u);
    rc_print("journal_open(rw)", rc);
    if (rc != STFS_OK) {
        free(scratch);
        free(headbuf);
        return 1;
    }

    rc = use_journal_root_head(&jctx, &hp);
    if (rc != STFS_OK) {
        /* 根日志区**首建**：d0_mkfs 只在总账登记 root_log_cluster=2（crossfile 自簇 4 起，
         * 故根日志区占簇 2..3 共 2 簇）。头记录由首次检查点建立。
         * ［演进注（2026-10-10，mkfs 日志区批次）：上句的**现况**已变——`d0_mkfs` 自本批次起
         *  即写入空日志区头，故本分支在它产出的卷上**已不可达**。上句原文一字未改，只在此
         *  就近追加。］ */
        stfs_journal_head_init_options_t init;

        printf("  root_head: ABSENT（rc=%d (%s)）→ 首建根日志区（簇 %u 起，2 簇）\n",
               (int)rc, rc_name(rc), (unsigned)jctx.root_cluster);
        memset(&init, 0, sizeof(init));
        init.struct_size = (uint32_t)sizeof(init);
        init.layer = STFS_JOURNAL_LAYER_TOP;
        init.folder_id = 1u;             /* 根文件夹（与 stfs_image format 同一约定） */
        init.parent_folder_id = 0u;
        init.parent_slot = 0u;
        init.log_clusters = 2u;
        init.entry_area_clusters = 1u;
        init.data_cluster = 0u;
        init.data_clusters = 1u;
        init.generation = 1u;
        rc = stfs_journal_head_init(headbuf, payload, &init);
        if (rc == STFS_OK) {
            rc = stfs_journal_head_write(&jctx, jctx.root_cluster, headbuf, payload);
        }
        rc_print("root_head_init", rc);
        if (rc != STFS_OK) {
            bad = 1;
            goto out;
        }
        printf("  root_head: initialized（layer=TOP folder_id=1 generation=1）\n");
    } else {
        printf("  root_head: present（layer=%u folder_id=%u generation=%llu entries=%u）\n",
               (unsigned)hp.layer, (unsigned)hp.folder_id,
               (unsigned long long)hp.generation, (unsigned)hp.entry_count);
    }

    rc = stfs_journal_checkpoint_begin(&jctx);
    rc_print("checkpoint_begin", rc);
    if (rc != STFS_OK) {
        bad = 1;
        goto out;
    }
    if (interrupt_at != STFS_JOURNAL_NO_INTERRUPT) {
        rc = stfs_journal_checkpoint_set_interrupt(&jctx, interrupt_at);
        rc_print("checkpoint_set_interrupt", rc);
        if (rc != STFS_OK) {
            bad = 1;
            goto out;
        }
        printf("  interrupt: 注入中断点 step=%u（该格不落定、游标不前进）\n",
               (unsigned)interrupt_at);
    }
    for (guard = 0u; guard < STFS_JOURNAL_CHECKPOINT_STEP_MAX + 2u; guard++) {
        stfs_checkpoint_report_t crep;

        memset(&crep, 0, sizeof(crep));
        crep.struct_size = (uint32_t)sizeof(crep);
        rc = stfs_journal_checkpoint_step(&jctx, &crep);
        entries_total = crep.entries_total;
        if (rc == STFS_ERR_INTERRUPTED) {
            printf("  step[%u]: INTERRUPTED（本格未落定；seq 停在 %u，续作时重跑）\n",
                   (unsigned)crep.seq, (unsigned)crep.seq);
            interrupted = 1;
            break;
        }
        if (rc != STFS_OK) {
            rc_print("checkpoint_step", rc);
            bad = 1;
            break;
        }
        steps++;
        printf("  step[%u]: layer=%u folder_id=%u depth=%u parent_seq=%u log_cluster=%u "
               "entries=%u steps_total=%u generation=%llu%s\n",
               (unsigned)crep.seq, (unsigned)crep.layer, (unsigned)crep.folder_id,
               (unsigned)crep.depth, (unsigned)crep.parent_seq,
               (unsigned)crep.log_cluster, (unsigned)crep.entries_affected,
               (unsigned)crep.steps_total, (unsigned long long)crep.generation,
               (crep.finished != 0u) ? " [finished]" : "");
        if (crep.finished != 0u) {
            finished = 1;
            break;
        }
    }
    if (interrupted != 0) {
        printf("checkpoint_result: INTERRUPTED finished=0 steps=%u\n", (unsigned)steps);
        bad = 1;                     /* 中断 ⇒ 非 0 退出：如实可见，不假装完成 */
        goto out;
    }
    if (finished == 0 || bad != 0) {
        printf("checkpoint_result: FAILED finished=0 steps=%u\n", (unsigned)steps);
        bad = 1;
        goto out;
    }
    {
        stfs_tree_report_t trep;

        memset(&trep, 0, sizeof(trep));
        trep.struct_size = (uint32_t)sizeof(trep);
        rc = stfs_journal_tree_consistent(&jctx, &trep);
        rc_print("tree_consistent", rc);
        printf("  tree: consistent=%u nodes=%u links=%u dangling=%u cycles=%u gen_regress=%u\n",
               (unsigned)trep.consistent, (unsigned)trep.nodes, (unsigned)trep.links,
               (unsigned)trep.dangling, (unsigned)trep.cycles,
               (unsigned)trep.generation_regress);
        if (rc != STFS_OK || trep.consistent != 1u) {
            bad = 1;
        }
    }
    printf("checkpoint_result: %s finished=%u steps=%u entries_total=%u\n",
           (bad == 0) ? "OK" : "FAILED", (finished != 0 && bad == 0) ? 1u : 0u,
           (unsigned)steps, (unsigned)entries_total);
out:
    stfs_journal_close(&jctx);
    free(scratch);
    free(headbuf);
    return bad;
}

/**
 * reclaim [path]：回收触发面 —— 卷簇状态清点 + 孤儿簇回收 + 水印如实对比。
 *
 * 批 70-F 起的口径（**唯一权威=包 70 分配器**）：
 *   · 状态清点仍走 40 的 E4 通道（`stfs_meta_alloc_query_states` → 宿主 `query_states`
 *     → `stfs_blk_alloc_states`）⇒ 读到的就是唯一权威的状态，不再存在第二套位图；
 *   · 回收**不再自己清位**（那是替身时代的第二权威，已随批 70-F 移除）：走包 70 的
 *     `hold(RECLAIM)` + `unhold` **授权通道**（`决策-有状态分配器.md` §8.2/§8.3：
 *     "`note_extent` + `hold` 合起来就是标回已用通道的宿主侧形态"）；
 *   · 给了 `path` 就先 `rm` 掉它：40 提交后会经 `free_clusters` → `release` 归还它的链，
 *     于是本次回收**有真凭据**（不是凭空清位）；报告分配器自己的 `released` 计数。
 * 诚实边界（如实打印，不编数字）：重建是**保守**的（`[0, wm)` 一律记为已用）⇒ 干净卷上
 *   水印之外不会有非本会话的占用，孤儿恒为 0；跨会话的**精确**回收需要"文件数据链的簇
 *   区间"，而 40 的 `FILE_EXTENTS` 目前只回 8 B `[runs][block_count]` ⇒ **无凭据不回收**
 *   （宁可少发，不可误发）。回收前后各算一次水印：下降即"回收有效"的证据。
 * 附：回收前先做 50 树自洽（树不自洽的卷不该做空间决策）。
 */
static int cmd_reclaim(use_vol_t *v, const char *path)
{
    stfs_journal_context_t jctx;
    stfs_blk_alloc_diag_t dg;
    uint8_t *scratch = NULL;
    uint8_t *states = NULL;
    uint32_t payload;
    uint64_t wm_before = 0u, wm_after = 0u;
    uint64_t scanned = 0u, nfree = 0u, ndelayed = 0u, nused = 0u;
    uint64_t nheld = 0u;
    uint64_t orphans = 0u, reclaimed = 0u;
    uint64_t used_beyond_wm = 0u;
    uint64_t alloc_used = 0u, alloc_total = 0u;
    uint64_t released_by_alloc = 0u;
    char why[256];
    stfs_status_t rc;
    int bad = 0;

    printf("=== reclaim（簇状态清点 + 孤儿簇回收 + 水印对比）===\n");
    vol_watermark(v, &wm_before, why, sizeof(why));
    printf("watermark: before next=%llu  (%s)\n", (unsigned long long)wm_before, why);

    /* 给了 path ⇒ 先删：40 的提交序会把它的链经 free_clusters → 分配器 release 归还。 */
    if (path != NULL) {
        printf("reclaim: 先删除 \"%s\"（回收凭据来自 40 的提交后释放）\n", path);
        if (cmd_rm(v, path, 0u) != 0) {
            printf("reclaim_result: FAILED（删除失败，无凭据不回收）\n");
            return 1;
        }
    }

    /* 回收门：50 树自洽（树存在时必须先自洽；ABSENT 如实打印不阻断——无树即无日志责任） */
    payload = v->cluster_size - 8u;
    scratch = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(payload));
    if (scratch == NULL) {
        fprintf(stderr, "宿主内存不足：日志暂存区\n");
        return 1;
    }
    rc = use_journal_open(v, &jctx, scratch, STFS_JOURNAL_SCRATCH_BYTES(payload), 1u);
    rc_print("journal_open(read-only)", rc);
    if (rc != STFS_OK) {
        bad = 1;
    } else {
        stfs_journal_head_prefix_t hp;

        rc = use_journal_root_head(&jctx, &hp);
        if (rc != STFS_OK) {
            printf("  journal_tree: ABSENT（rc=%d (%s)）——无日志树，回收门无树可校\n",
                   (int)rc, rc_name(rc));
        } else {
            stfs_tree_report_t trep;

            memset(&trep, 0, sizeof(trep));
            trep.struct_size = (uint32_t)sizeof(trep);
            rc = stfs_journal_tree_consistent(&jctx, &trep);
            rc_print("tree_consistent(回收门)", rc);
            printf("  tree: consistent=%u nodes=%u dangling=%u cycles=%u gen_regress=%u\n",
                   (unsigned)trep.consistent, (unsigned)trep.nodes,
                   (unsigned)trep.dangling, (unsigned)trep.cycles,
                   (unsigned)trep.generation_regress);
            if (rc != STFS_OK || trep.consistent != 1u) {
                bad = 1;             /* 树不自洽 ⇒ 拒做空间决策（如实红） */
            }
        }
        stfs_journal_close(&jctx);
    }
    free(scratch);
    if (bad != 0) {
        printf("reclaim_result: FAILED（回收门未过）\n");
        return 1;
    }

    /* 簇状态清点：走 40 的 E4 通道（stfs_meta_alloc_query_states → 宿主 query_states）。 */
    states = (uint8_t *)malloc(8192u);
    if (states == NULL) {
        fprintf(stderr, "宿主内存不足：簇状态缓冲\n");
        return 1;
    }
    {
        uint64_t first = 0u;
        uint64_t total = v->alloc.nclusters;

        while (first < total) {
            uint32_t n = (uint32_t)((total - first > 8192u) ? 8192u : (total - first));
            uint32_t i;

            rc = stfs_meta_alloc_query_states(v->volume, first, n, states);
            if (rc != STFS_OK) {
                rc_print("alloc_query_states", rc);
                bad = 1;
                break;
            }
            for (i = 0u; i < n; i++) {
                scanned++;
                if (states[i] == 2u) {
                    nused++;
                    if (first + (uint64_t)i >= wm_before) {
                        /* 水印之外的 USED：先试着经**授权通道**拿走它 ——
                         * `hold` 能成功 ⇒ 它不是本会话发出的（真孤儿/外部占用）；
                         * 被拒（OVERLAP）⇒ 有主（本会话已发出），**不回收**。
                         * 拿到的随即 `unhold` 撤销持有 ⇒ 区间回到空闲、可被重新发出。 */
                        used_beyond_wm++;
                        if (stfs_blk_alloc_hold(USE_ALLOC_CTX(v), first + i, 1u,
                                                (uint32_t)STFS_BLK_ALLOC_PURPOSE_RECLAIM)
                                == STFS_BLK_OK) {
                            orphans++;
                            if (stfs_blk_alloc_unhold(USE_ALLOC_CTX(v), first + i, 1u)
                                    == STFS_BLK_OK) {
                                reclaimed++;
                            }
                        }
                    }
                } else if (states[i] == 1u) {
                    ndelayed++;
                } else {
                    nfree++;
                }
            }
            first += n;
        }
    }
    free(states);
    if (bad != 0) {
        printf("reclaim_result: FAILED（簇状态清点中断）\n");
        return 1;
    }
    /* 分配器自己的账（唯一权威的面）：空间、保留、本会话回收量、降级可见性。 */
    memset(&dg, 0, sizeof(dg));
    dg.struct_size = (uint32_t)sizeof(dg);
    if (stfs_blk_alloc_space(USE_ALLOC_CTX(v), &alloc_used, &alloc_total) == STFS_BLK_OK &&
        stfs_blk_alloc_diag(USE_ALLOC_CTX(v), &dg) == STFS_BLK_OK) {
        nheld = dg.held_clusters;
        released_by_alloc = dg.released_total;
        printf("alloc_space: used=%llu total=%llu held=%llu released_by_allocator=%llu "
               "free_via_hold=%llu degraded_no_bad=%u epoch=%llu\n",
               (unsigned long long)alloc_used, (unsigned long long)alloc_total,
               (unsigned long long)nheld, (unsigned long long)released_by_alloc,
               (unsigned long long)v->alloc.free_via_hold,
               (unsigned)dg.degraded_no_bad, (unsigned long long)dg.rebuild_epoch);
    } else {
        printf("alloc_space: NOT_SUPPORTED（分配器未就绪：只读挂载或重建失败）\n");
        bad = 1;
    }
    vol_watermark(v, &wm_after, why, sizeof(why));
    printf("reclaim: scanned=%llu used=%llu free=%llu delayed=%llu held=%llu "
           "used_beyond_wm=%llu orphans=%llu reclaimed=%llu released_by_allocator=%llu "
           "free_via_hold=%llu\n",
           (unsigned long long)scanned, (unsigned long long)nused,
           (unsigned long long)nfree, (unsigned long long)ndelayed,
           (unsigned long long)nheld, (unsigned long long)used_beyond_wm,
           (unsigned long long)orphans, (unsigned long long)reclaimed,
           (unsigned long long)released_by_alloc,
           (unsigned long long)v->alloc.free_via_hold);
    if (orphans == 0u && released_by_alloc == 0u && v->alloc.free_via_hold == 0u) {
        printf("reclaim_note: 本次无凭据可回收（重建保守：[0,%llu) 一律记为已用；"
               "跨会话精确回收受 40 的 FILE_EXTENTS 只回 8 B 所限，无凭据不回收）\n",
               (unsigned long long)wm_before);
    }
    printf("watermark: after next=%llu  (%s)\n", (unsigned long long)wm_after, why);
    if (bad != 0) {
        printf("reclaim_result: FAILED（分配器未就绪）\n");
        return 1;
    }
    printf("reclaim_result: OK orphans=%llu reclaimed=%llu\n",
           (unsigned long long)orphans, (unsigned long long)reclaimed);
    return 0;
}

/* 整理后复验（compact 与 defrag 原先各抄一份）：整文件读回 + CRC32C 对拍。读/比对
 * 打印逐字同改前；返回 0 = 一致，1 = 读不满或 CRC 不符（调用方置 bad），-1 = malloc 失败
 * （调用方按自己的清理路径收尾）。crc_after 只在算出来时回填（同改前的赋值点）。 */
static int use_verify_content_crc(use_vol_t *v, stfs_handle_t h, uint64_t size,
                                  uint32_t crc_before, uint32_t *io_crc_after)
{
    stfs_buffer_segment_t seg;
    stfs_read_options_t ro;
    stfs_read_result_t rr;
    uint8_t *verify;
    stfs_status_t rc;
    uint32_t crc_after;
    int bad = 0;

    verify = (uint8_t *)malloc((size_t)size);
    if (verify == NULL) {
        return -1;
    }
    memset(&seg, 0, sizeof(seg));
    seg.offset = 0u;
    seg.length = size;
    memset(&ro, 0, sizeof(ro));
    ro.struct_size = (uint32_t)sizeof(ro);
    ro.handle = h;
    ro.offset = 0u;
    ro.base = verify;
    ro.segment_count = 1u;
    ro.segments = &seg;
    ro.allow_partial = 0u;
    memset(&rr, 0, sizeof(rr));
    rr.struct_size = (uint32_t)sizeof(rr);
    rc = stfs_meta_file_read(v->volume, &ro, &rr);
    rc_print("file_read(复验)", rc);
    if (rc != STFS_OK || rr.bytes_read != size) {
        bad = 1;
    } else {
        crc_after = stfs_sp_crc32c(verify, (size_t)size);
        if (io_crc_after != NULL) { *io_crc_after = crc_after; }
        if (crc_after != crc_before) {
            printf("  content: MISMATCH（整理前后 CRC32C 不符 %08X→%08X）\n",
                   (unsigned)crc_before, (unsigned)crc_after);
            bad = 1;
        } else {
            printf("  content: crc32c=0x%08X 整理前后一致\n", (unsigned)crc_after);
        }
    }
    free(verify);
    return bad;
}

/**
 * compact <path>：文件级整理 —— 整文件读回 → 整写重写。
 * 40 的 file_write 走 file_data_relayout（读旧 + 新链 + 提交后释放旧链），
 * 分配器**连续优先** ⇒ 重写后段数只减不增。段数（runs）前后对比如实打印，
 * 内容 CRC32C 前后必须一致（整理不许改数据）。
 */
static int cmd_compact(use_vol_t *v, const char *path)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    uint8_t out[8];
    uint8_t *buf = NULL;
    uint32_t out_len;
    uint32_t runs_before = 0u, blocks_before = 0u, runs_after = 0u, blocks_after = 0u;
    uint32_t crc_before = 0u, crc_after = 0u;
    stfs_status_t rc;
    int bad = 0;

    printf("=== compact（文件级整理：整链重布局 ⇒ 连续段合并）===\n");
    if (use_open_file_arg(v, "compact", path,
                          "（目录整理=墓碑压实，40 尚无公开面 ⇒ 如实拒绝）", &parent, leaf,
                          (uint32_t)sizeof(leaf), &h, &at) != 0) {
        return 1;
    }
    if (at.size_bytes > USE_FILE_MAX_BYTES) {
        printf("compact %s: size=%llu 超本工具缓冲上限 %u B（如实拒绝；实现侧无此上限）\n",
               path, (unsigned long long)at.size_bytes, (unsigned)USE_FILE_MAX_BYTES);
        use_close_file(h);
        return 1;
    }

    memset(out, 0, sizeof(out));
    out_len = (uint32_t)sizeof(out);
    rc = stfs_meta_file_ioctl(v->volume, h, (uint32_t)STFS_META_IOCTL_FILE_EXTENTS,
                              NULL, 0u, out, &out_len);
    if (rc != STFS_OK || out_len < 8u) {
        rc_print("extents(before)", rc);
        use_close_file(h);
        return 1;
    }
    runs_before = use_rd32(out);
    blocks_before = use_rd32(out + 4u);

    if (at.size_bytes != 0u) {
        stfs_buffer_segment_t seg;
        stfs_read_options_t ro;
        stfs_read_result_t rr;
        stfs_write_options_t wo;
        stfs_write_result_t wr;

        buf = (uint8_t *)malloc((size_t)at.size_bytes);
        if (buf == NULL) {
            fprintf(stderr, "宿主内存不足：%llu B\n", (unsigned long long)at.size_bytes);
            use_close_file(h);
            return 1;
        }
        memset(&seg, 0, sizeof(seg));
        seg.offset = 0u;
        seg.length = at.size_bytes;
        memset(&ro, 0, sizeof(ro));
        ro.struct_size = (uint32_t)sizeof(ro);
        ro.handle = h;
        ro.offset = 0u;
        ro.base = buf;
        ro.segment_count = 1u;
        ro.segments = &seg;
        ro.allow_partial = 0u;
        memset(&rr, 0, sizeof(rr));
        rr.struct_size = (uint32_t)sizeof(rr);
        rc = stfs_meta_file_read(v->volume, &ro, &rr);
        rc_print("file_read(全量)", rc);
        if (rc != STFS_OK || rr.bytes_read != at.size_bytes) {
            bad = 1;
        }
        if (bad == 0) {
            crc_before = stfs_sp_crc32c(buf, (size_t)at.size_bytes);
            memset(&wo, 0, sizeof(wo));
            wo.struct_size = (uint32_t)sizeof(wo);
            wo.handle = h;
            wo.offset = 0u;
            wo.base = buf;
            wo.segment_count = 1u;
            wo.mode = 0u;
            wo.preallocate_bytes = 0u;
            wo.segments = &seg;
            memset(&wr, 0, sizeof(wr));
            wr.struct_size = (uint32_t)sizeof(wr);
            rc = stfs_meta_file_write(v->volume, &wo, &wr);
            rc_print("file_write(重排)", rc);
            if (rc != STFS_OK || wr.bytes_written != at.size_bytes) {
                bad = 1;
            }
        }
    }
    use_close_file(h);
    h = STFS_HANDLE_INVALID;
    if (bad != 0) {
        free(buf);
        printf("compact_result: FAILED（读写阶段）\n");
        return 1;
    }

    /* 重开读回：段数 after + 内容 CRC 复算（整理不许改数据） */
    memset(&at, 0, sizeof(at));
    rc = file_open_exist(v, parent, leaf, &h, &at);
    if (rc != STFS_OK) {
        rc_print("file_open(after)", rc);
        free(buf);
        return 1;
    }
    memset(out, 0, sizeof(out));
    out_len = (uint32_t)sizeof(out);
    rc = stfs_meta_file_ioctl(v->volume, h, (uint32_t)STFS_META_IOCTL_FILE_EXTENTS,
                              NULL, 0u, out, &out_len);
    if (rc != STFS_OK || out_len < 8u) {
        rc_print("extents(after)", rc);
        use_close_file(h);
        free(buf);
        return 1;
    }
    runs_after = use_rd32(out);
    blocks_after = use_rd32(out + 4u);
    if (at.size_bytes != 0u && buf != NULL) {
        int vbad = use_verify_content_crc(v, h, at.size_bytes, crc_before, &crc_after);

        if (vbad < 0) {
            use_close_file(h);
            free(buf);
            return 1;
        }
        if (vbad != 0) {
            bad = 1;
        }
    }
    use_close_file(h);
    free(buf);

    printf("compact: %s size=%llu runs %u→%u blocks %u→%u\n",
           path, (unsigned long long)at.size_bytes,
           (unsigned)runs_before, (unsigned)runs_after,
           (unsigned)blocks_before, (unsigned)blocks_after);
    if (bad == 0 && runs_after > runs_before) {
        /* 连续优先分配下段数**只减不增**；增多 = 整理反而切碎，如实红。 */
        printf("  runs 增多（%u→%u）：整理方向错误\n",
               (unsigned)runs_before, (unsigned)runs_after);
        bad = 1;
    }
    printf("compact_result: %s runs_before=%u runs_after=%u blocks_before=%u blocks_after=%u\n",
           (bad == 0) ? "OK" : "FAILED",
           (unsigned)runs_before, (unsigned)runs_after,
           (unsigned)blocks_before, (unsigned)blocks_after);
    return bad;
}

/* ------------------------------------------------- 包 70 分配器：操作面 */

/** 在主体表里按身份找行（kind + a + b 三个标量字段比对；不做整结构 memcmp）。 */
static const stfs_meta_subject_entry_t *subject_find(const use_vol_t *v,
                                                     const stfs_subject_t *key)
{
    const stfs_meta_subject_table_t *stt = stfs_meta_subject_table_of(v->volume);
    uint32_t i;

    if (stt == NULL) {
        return NULL;
    }
    for (i = 0u; i < stt->head.count; i++) {
        const stfs_meta_subject_entry_t *e = &stt->entries[i];

        if (e->subject.kind == key->kind && e->subject.a == key->a &&
            e->subject.b == key->b) {
            return e;
        }
    }
    return NULL;
}

/** 按游程展开打印一段簇状态（最多 max_runs 段，超出如实说"还有多少未展开"）。 */
static void alloc_dump_states(const stfs_cluster_state_t *st, uint64_t first, uint32_t count,
                              uint32_t max_runs)
{
    uint32_t i = 0u;
    uint32_t printed = 0u;

    while (i < count && printed < max_runs) {
        uint32_t j = i + 1u;

        while (j < count && st[j] == st[i]) { j++; }
        printf("    [%llu, %llu): %s\n",
               (unsigned long long)(first + (uint64_t)i), (unsigned long long)(first + (uint64_t)j),
               (st[i] == STFS_CLUSTER_FREE) ? "空闲" : "已用");
        printed++;
        i = j;
    }
    if (i < count) {
        printf("    ...（还有 %u 簇未展开）\n", (unsigned)(count - i));
    }
}

/**
 * alloc <info|states|check> [--offset F] [--len N] —— 包 70 有状态分配器的**操作面**。
 *
 * 为什么必须有这个面：批 70-F 的公开符号（`init`/`note_extent`/`seal`/`reserve`/
 * `release`/`states`/`space`/`hold`/`unhold`/`diag`）各自都要有**真实生产消费者**。
 * 宿主回调五件套覆盖了 reserve/release/states/space；而 `hold`/`unhold` 的"保留区
 * 也报已用"语义在挂载期**没有** 40 的调用点（那是 T8"挂载期预留 + 提交时直写"窗口里
 * 的动作），故在这里给出操作面，并把 reclaim 的回收通道也接到它上面。
 *
 * `check` 是**带牙的自检**（不是自说自话）：
 *   ① reserve 一段 A ⇒ `states(A)` 必须全报"已用"；
 *   ② release(A) ⇒ `states(A)` 必须全报"空闲"；
 *   ③ hold(A, RECLAIM) ⇒ `states(A)` **必须**全报"已用"（R1：保留区不得被当成空闲）；
 *   ④ 对**已保留**的 A 调 release ⇒ **必须**被拒（NOT_HELD：未持有不得归还）；
 *   ⑤ 再 reserve 一次 ⇒ 抽到的 B **必须** != A（保留区不许被发出）；
 *   ⑥ unhold(A) ⇒ `states(A)` 回到"空闲"，且 A **必须**能被重新发出（真的放回去了）。
 *   任一"必须"不成立 ⇒ 打 FAILED 并返回 1（e2e 会因此变红）。
 */
/** INV-8 水位对照：`inv8_used_bytes` 是否等于"包 70 的 used × cluster_size"。
 *
 *  **同进程**才有效：跨进程会重新挂载，40 在挂载时（`ledger.c` 阶段 8）会重新回报一次，
 *  把「本次会话内的陈旧」掩盖掉 —— 这也是为什么必须在这里（进程内）量。
 *
 *  默认**不打印**（不给 e2e 输出添噪）：置 `STFS_USE_TRACE_INV8=1` 才输出。
 *  它存在的意义：让「闸门的水位到底是谁在喂」成为**可复核的事实**，而不是读代码猜。
 */
static void use_print_inv8(use_vol_t *v, const char *tag)
{
    stfs_st_space_t sp;
    uint64_t used = 0u, total = 0u;

    if (getenv("STFS_USE_TRACE_INV8") == NULL) {
        return;
    }
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    (void)stfs_blk_alloc_space(USE_ALLOC_CTX(v), &used, &total);
    if (stfs_st_space_query(v->mctx.storage_handle, &sp) != STFS_OK) {
        printf("inv8[%s]: 查询被拒\n", tag);
        return;
    }
    printf("inv8[%s]: used_bytes=%llu vs 70_used*cs=%llu ? %s\n", tag,
           (unsigned long long)sp.used_bytes,
           (unsigned long long)(used * (uint64_t)v->cluster_size),
           (sp.used_bytes == used * (uint64_t)v->cluster_size) ? "YES" : "NO");
}

static int cmd_alloc(use_vol_t *v, const char *verb, uint64_t first, uint64_t len)
{
    stfs_blk_alloc_diag_t dg;
    stfs_cluster_state_t *st = NULL;
    uint64_t used = 0u;
    uint64_t total = 0u;
    uint64_t a = 0u, b = 0u, c = 0u;
    uint32_t n;
    uint32_t i;
    uint32_t nfree = 0u, nused = 0u;
    int reserve_marked = 1;
    int release_cleared = 1;
    int held_used = 1;
    int unhold_ok = 1;
    int rel_rejected = 0;
    int disjoint = 0;
    int reuse_ok = 0;
    stfs_blk_status_t stx;

    if (v->alloc.ready == 0u) {
        printf("alloc: NOT_SUPPORTED（分配器未就绪：只读挂载或重建失败）\n");
        return 1;
    }
    if (verb == NULL || strcmp(verb, "info") == 0) {
        memset(&dg, 0, sizeof(dg));
        dg.struct_size = (uint32_t)sizeof(dg);
        if (stfs_blk_alloc_space(USE_ALLOC_CTX(v), &used, &total) != STFS_BLK_OK ||
            stfs_blk_alloc_diag(USE_ALLOC_CTX(v), &dg) != STFS_BLK_OK) {
            printf("alloc_info: FAILED（查询被拒）\n");
            return 1;
        }
        printf("alloc_info: sealed=%u epoch=%llu total=%llu used=%llu free=%llu held=%llu "
               "reserved_total=%llu released_total=%llu marked_bad=%llu bad_unknown=%llu "
               "bad_skip=%llu reject_unknown_bad=%llu degraded_no_bad=%u flags=0x%x\n",
               (unsigned)dg.sealed, (unsigned long long)dg.rebuild_epoch,
               (unsigned long long)dg.total_clusters, (unsigned long long)dg.used_clusters,
               (unsigned long long)dg.free_clusters, (unsigned long long)dg.held_clusters,
               (unsigned long long)dg.reserved_total, (unsigned long long)dg.released_total,
               (unsigned long long)dg.bad_marked_clusters,
               (unsigned long long)dg.bad_unknown_clusters,
               (unsigned long long)dg.bad_skip_clusters,
               (unsigned long long)dg.reject_unknown_bad, (unsigned)dg.degraded_no_bad,
               (unsigned)dg.flags_seen);
        printf("alloc_info: space_used=%llu/%llu 簇（%.3f%%）  wm=%llu  nclusters=%llu\n",
               (unsigned long long)used, (unsigned long long)total,
               (total != 0u) ? (100.0 * (double)used / (double)total) : 0.0,
               (unsigned long long)v->alloc.wm, (unsigned long long)v->alloc.nclusters);
        /* INV-8 闸门的**输入**：30 侧水位。以前它是死数据（没人调 set_used）；
           现在 `use_alloc_clusters` / `use_free_clusters` 每次都回报 ⇒ 这里必须与上面的
           `used`（包 70 的权威）**同步**。不同步 = 胶水没接上（判据可见）。 */
        {
            stfs_st_space_t sp;

            memset(&sp, 0, sizeof(sp));
            sp.struct_size = (uint32_t)sizeof(sp);
            if (stfs_st_space_query(v->mctx.storage_handle, &sp) == STFS_OK) {
                printf("alloc_info: inv8_used_bytes=%llu free_bytes=%llu allocatable_free_bytes=%llu "
                       "(包 70 的 used × cluster_size = %llu)\n",
                       (unsigned long long)sp.used_bytes, (unsigned long long)sp.free_bytes,
                       (unsigned long long)sp.allocatable_free_bytes,
                       (unsigned long long)(used * (uint64_t)v->cluster_size));
            } else {
                printf("alloc_info: inv8 查询被拒（水位不可观测 ⇒ 闸门不可验证）\n");
            }
        }
        printf("alloc_info: host_side free_via_hold=%llu free_reject=%llu busy_fail=%llu\n",
               (unsigned long long)v->alloc.free_via_hold,
               (unsigned long long)v->alloc.free_reject,
               (unsigned long long)v->alloc.busy_fail);
        printf("alloc_info_result: OK\n");
        return 0;
    }
    if (strcmp(verb, "states") == 0) {
        n = (len == 0u) ? 16u : (uint32_t)len;
        if ((uint64_t)n > 4096u) {
            printf("alloc_states: 请求 %u 簇超过本工具打印上限 4096 ⇒ 截断（如实）\n", (unsigned)n);
            n = 4096u;
        }
        if (first + (uint64_t)n > v->alloc.nclusters) {
            printf("alloc_states: 越界（first=%llu len=%u nclusters=%llu）\n",
                   (unsigned long long)first, (unsigned)n,
                   (unsigned long long)v->alloc.nclusters);
            return 1;
        }
        st = (stfs_cluster_state_t *)malloc((size_t)n * sizeof(*st));
        if (st == NULL) {
            fprintf(stderr, "宿主内存不足：状态缓冲\n");
            return 1;
        }
        stx = stfs_blk_alloc_states(USE_ALLOC_CTX(v), first, n, st);
        if (stx != STFS_BLK_OK) {
            printf("alloc_states: FAILED rc=%d\n", (int)stx);
            free(st);
            return 1;
        }
        for (i = 0u; i < n; i++) {
            if (st[i] == STFS_CLUSTER_FREE) { nfree++; } else { nused++; }
        }
        printf("=== alloc states（[%llu, %llu) 共 %u 簇：用 %u / 空 %u）===\n",
               (unsigned long long)first, (unsigned long long)(first + (uint64_t)n),
               (unsigned)n, (unsigned)nused, (unsigned)nfree);
        alloc_dump_states(st, first, n, 32u);
        free(st);
        printf("alloc_states_result: OK first=%llu count=%u used=%u free=%u\n",
               (unsigned long long)first, (unsigned)n, (unsigned)nused, (unsigned)nfree);
        return 0;
    }
    if (strcmp(verb, "check") == 0) {
        n = (len == 0u) ? 8u : (uint32_t)len;
        if (n > 256u) { n = 256u; }
        st = (stfs_cluster_state_t *)malloc((size_t)n * sizeof(*st));
        if (st == NULL) {
            fprintf(stderr, "宿主内存不足：状态缓冲\n");
            return 1;
        }
        printf("=== alloc check（保留窗口三态自检：reserve / release / hold / unhold）===\n");
        printf("alloc_check: nclusters=%llu wm=%llu len=%u\n",
               (unsigned long long)v->alloc.nclusters, (unsigned long long)v->alloc.wm,
               (unsigned)n);
        /* ① reserve */
        if (stfs_blk_alloc_reserve(USE_ALLOC_CTX(v), n, STFS_BLK_ALLOC_PURPOSE_NORMAL, &a)
                != STFS_BLK_OK) {
            printf("alloc_check: reserve 失败（无空闲 segment）⇒ FAILED\n");
            free(st);
            printf("alloc_check_result: FAILED\n");
            return 1;
        }
        printf("alloc_check: ① reserve -> A=%llu len=%u\n", (unsigned long long)a, (unsigned)n);
        if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), a, n, st) != STFS_BLK_OK) {
            free(st);
            printf("alloc_check_result: FAILED\n");
            return 1;
        }
        for (i = 0u; i < n; i++) {
            if (st[i] == STFS_CLUSTER_FREE) { reserve_marked = 0; }
        }
        if (reserve_marked == 0) {
            printf("alloc_check: reserve 后仍有簇报\"空闲\" ⇒ FAILED\n");
        }
        use_print_inv8(v, "after-reserve");
        /* ② release（刚发出的、属于本会话 ⇒ 必须被接受） */
        if (stfs_blk_alloc_release(USE_ALLOC_CTX(v), a, n) != STFS_BLK_OK) {
            printf("alloc_check: release(A) 被拒 ⇒ FAILED\n");
            release_cleared = 0;
        } else if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), a, n, st) == STFS_BLK_OK) {
            for (i = 0u; i < n; i++) {
                if (st[i] != STFS_CLUSTER_FREE) { release_cleared = 0; }
            }
            printf("alloc_check: ② release(A) -> states 全部回到\"空闲\"%s\n",
                   (release_cleared != 0) ? "✓" : "（仍有已用 ⇒ FAILED）");
        } else {
            release_cleared = 0;
        }
        /* ③ hold：保留区必须报"已用"（R1） */
        if (stfs_blk_alloc_hold(USE_ALLOC_CTX(v), a, n,
                                (uint32_t)STFS_BLK_ALLOC_PURPOSE_RECLAIM) != STFS_BLK_OK) {
            printf("alloc_check: hold(A) 被拒 ⇒ FAILED\n");
            held_used = 0;
        } else if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), a, n, st) == STFS_BLK_OK) {
            for (i = 0u; i < n; i++) {
                if (st[i] == STFS_CLUSTER_FREE) { held_used = 0; }
            }
            printf("alloc_check: ③ hold(A, RECLAIM) -> states 全部报\"已用\"%s\n",
                   (held_used != 0) ? "✓" : "（有簇报空闲 ⇒ FAILED）");
        } else {
            held_used = 0;
        }
        /* ④ 已保留 ⇒ release 必须被拒 */
        if (stfs_blk_alloc_release(USE_ALLOC_CTX(v), a, n) == STFS_BLK_ERR_NOT_HELD) {
            rel_rejected = 1;
        }
        printf("alloc_check: ④ release(已保留的 A) -> %s\n",
               (rel_rejected != 0) ? "被拒（NOT_HELD）✓" : "竟然被接受 ⇒ FAILED");
        /* ⑤ 再 reserve ⇒ 必须抽到别的段（保留区不许被发出） */
        if (stfs_blk_alloc_reserve(USE_ALLOC_CTX(v), n, STFS_BLK_ALLOC_PURPOSE_NORMAL, &b)
                != STFS_BLK_OK) {
            printf("alloc_check: 保留后再 reserve 失败 ⇒ FAILED\n");
        } else {
            disjoint = (b != a) ? 1 : 0;
            printf("alloc_check: ⑤ reserve -> B=%llu（A=%llu）%s\n",
                   (unsigned long long)b, (unsigned long long)a,
                   (disjoint != 0) ? "不重叠 ✓" : "与保留区重叠 ⇒ FAILED");
        }
        /* ⑥ unhold ⇒ 真的放回可复用 */
        if (stfs_blk_alloc_unhold(USE_ALLOC_CTX(v), a, n) != STFS_BLK_OK) {
            printf("alloc_check: unhold(A) 被拒 ⇒ FAILED\n");
            unhold_ok = 0;
        } else if (stfs_blk_alloc_reserve(USE_ALLOC_CTX(v), n,
                                          STFS_BLK_ALLOC_PURPOSE_NORMAL, &c) == STFS_BLK_OK) {
            reuse_ok = (c == a) ? 1 : 0;
            printf("alloc_check: ⑥ unhold(A) -> 再 reserve 得到 %llu %s\n",
                   (unsigned long long)c, (reuse_ok != 0) ? "= A（真的放回去了）✓" : "≠ A");
            (void)stfs_blk_alloc_release(USE_ALLOC_CTX(v), c, n);
        } else {
            unhold_ok = 0;
        }
        if (b != 0u) {
            (void)stfs_blk_alloc_release(USE_ALLOC_CTX(v), b, n);
        }
        use_print_inv8(v, "alloc-check-end");   /* 同一份判据，不复制第二段比较 */
        free(st);
        printf("alloc_hold_result: OK A=%llu B=%llu len=%u reserve_marked_used=%d "
               "release_cleared=%d hold_reported_used=%d disjoint=%d "
               "release_on_hold_rejected=%d unhold_ok=%d reused_after_unhold=%d\n",
               (unsigned long long)a, (unsigned long long)b, (unsigned)n, reserve_marked,
               release_cleared, held_used, disjoint, rel_rejected, unhold_ok, reuse_ok);
        if (reserve_marked != 0 && release_cleared != 0 && held_used != 0 && rel_rejected != 0 &&
            disjoint != 0 && unhold_ok != 0 && reuse_ok != 0) {
            printf("alloc_check_result: OK\n");
            return 0;
        }
        printf("alloc_check_result: FAILED\n");
        return 1;
    }
    printf("alloc: 未知子动作 \"%s\"（可选 info / states / check）\n", verb);
    return 2;
}

/* ==========================================================================
 * 70-G：块级整理的**真实接线**（AC-70.11 从"自述"升级为"实测"）
 * ==========================================================================
 *
 * 出处：AC-70.11 原先只有包内用例的自述（顺序闸门 + 中断自洽都是本包自己说的），
 * 50 层的日志偏移接口**从没被真的调过**。本节把它接上：
 *   · 实测探针真的去读"父日志条目里的 `child_cluster`"，走的是 50 的**公开读面**
 *     （`stfs_journal_head_read()` + `stfs_journal_entry_read()`）；
 *   · 实测值交给 `stfs_defrag_block_wired()`，**只有实测值 == 目标新簇**才落
 *     "先更新偏移（seq=1）、后释放旧块（seq=2）"；测不到 ⇒ NOT_WIRED、
 *     测到不符 ⇒ OFFSET_MISMATCH，两种都**一个簇都不放**。
 *
 * 场景取**真实语义**而不是拿文件块硬套日志：父日志条目的 `child_cluster` 指的正是
 * **子文件夹日志区的物理起始簇**（`stfs_journal_layout.h:174-185`）⇒ 一次"日志区搬家"
 * 就是 A→B 并把父条目改指 B。建区 / 写条目 / 读回全部只用 50 的公开面
 * （`head_init` / `head_write` / `entry_append` / `head_read` / `entry_read`），
 * **不复制任何盘上布局**（不碰 `entry_area_off` / `entry_stride` 这些私有字段）。
 */

#define USE_DEFRAG_JOURNAL_OK      0u  /* 正片：实测成立 ⇒ 落顺序、释放旧区 */
#define USE_DEFRAG_JOURNAL_NOPROBE 1u  /* 负对照：拔掉探针 ⇒ 期望 NOT_WIRED */
#define USE_DEFRAG_JOURNAL_LIE     2u  /* 负对照：谎报目标 ⇒ 期望 OFFSET_MISMATCH */
#define USE_DEFRAG_JOURNAL_STOP    3u  /* 逐点中断：偏移已更新、旧区未释放（须自洽） */

/** 一段日志区的簇数（与 checkpoint 首建根区同一形状：2 簇 = 头簇 + 条目区 1 簇）。 */
#define USE_JOURNAL_ZONE_CLUSTERS 2u

/** 50 层实测探针的上下文：真的读哪个父日志区的哪个槽位。 */
typedef struct use_journal_probe_ctx {
    stfs_journal_context_t *jctx;
    stfs_cluster_t          parent_cluster;  /* 父日志区起始簇 */
    uint32_t                slot;            /* 父条目区里的槽位下标 */
    uint8_t                *headbuf;         /* 实测用的头记录缓冲（调用方给） */
    uint32_t                head_bytes;
    uint64_t                calls;           /* 真实调用次数（未接线时必须是 0） */
} use_journal_probe_ctx_t;

/**
 * 实测探针：**真的**用 50 的公开读面读回父日志条目。返回值契约照 `stfs_defrag_offset_probe_fn`：
 * 返回 `STFS_BLK_OK` 且 `*out_measured == 1` 才算测到；读不出/解不出 ⇒ 报非 OK 且
 * `*out_measured = 0`（**"测不到"绝不冒充"测到了"**）。
 */
static stfs_blk_status_t use_probe_journal_child(void *cookie, uint64_t file_id,
                                                uint64_t old_lba, uint64_t new_lba,
                                                uint64_t *out_offset, uint8_t *out_measured)
{
    use_journal_probe_ctx_t *c = (use_journal_probe_ctx_t *)cookie;
    stfs_journal_head_prefix_t hp;
    stfs_journal_parent_entry_t ent;
    stfs_status_t rc;

    (void)file_id; (void)old_lba; (void)new_lba;
    if (c == NULL || c->jctx == NULL || c->headbuf == NULL ||
        out_offset == NULL || out_measured == NULL) {
        return STFS_BLK_ERR_BADARG;
    }
    c->calls++;
    *out_measured = 0u;
    memset(&hp, 0, sizeof(hp));
    memset(&ent, 0, sizeof(ent));
    rc = stfs_journal_head_read(c->jctx, c->parent_cluster, c->headbuf, c->head_bytes, &hp);
    if (rc != STFS_OK) {
        return STFS_BLK_ERR_NOT_WIRED;          /* 头读不出 ⇒ 测不到（不猜） */
    }
    rc = stfs_journal_entry_read(c->jctx, c->parent_cluster, c->headbuf, c->head_bytes,
                                 c->slot, &ent);
    if (rc != STFS_OK) {
        return STFS_BLK_ERR_NOT_WIRED;
    }
    *out_offset = (uint64_t)ent.child_cluster;  /* ← 唯一权威：50 读回来的父条目 */
    *out_measured = 1u;
    return STFS_BLK_OK;
}

/**
 * 实测探针②：**文件路径**。文件自己的"偏移"= 40 主体表行里的对象簇
 * （`stfs_meta_context_t::subject_table` 是**宿主契约**的公开面，见 `stfs_meta_layout.h`），
 * 真查一次就是实测值；查不到 ⇒ 测不到。
 */
typedef struct use_subject_probe_ctx {
    const use_vol_t      *v;
    const stfs_subject_t *key;
} use_subject_probe_ctx_t;

static stfs_blk_status_t use_probe_subject_offset(void *cookie, uint64_t file_id,
                                                 uint64_t old_lba, uint64_t new_lba,
                                                 uint64_t *out_offset, uint8_t *out_measured)
{
    use_subject_probe_ctx_t *c = (use_subject_probe_ctx_t *)cookie;
    const stfs_meta_subject_entry_t *e;

    (void)file_id; (void)old_lba; (void)new_lba;
    if (c == NULL || c->v == NULL || c->key == NULL ||
        out_offset == NULL || out_measured == NULL) {
        return STFS_BLK_ERR_BADARG;
    }
    *out_measured = 0u;
    e = subject_find(c->v, c->key);
    if (e == NULL) {
        return STFS_BLK_ERR_NOT_WIRED;          /* 查不到 ⇒ 测不到（不猜"没动"） */
    }
    *out_offset = (uint64_t)e->obj_cluster;
    *out_measured = 1u;
    return STFS_BLK_OK;
}

/** 区间是否**全为**某态（0 = 全空闲 / 2 = 全已用）；越界 / 读不到 ⇒ 0（不假装成立）。 */
static uint8_t use_range_all(use_vol_t *v, stfs_cluster_t first, uint32_t n,
                            stfs_cluster_state_t want)
{
    stfs_cluster_state_t *tmp;
    uint32_t i;
    uint8_t all = 1u;

    if (v == NULL || n == 0u) {
        return 0u;
    }
    tmp = (stfs_cluster_state_t *)malloc((size_t)n * sizeof(*tmp));
    if (tmp == NULL) {
        return 0u;
    }
    if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), (uint64_t)first, (uint64_t)n, tmp) != STFS_BLK_OK) {
        free(tmp);
        return 0u;
    }
    for (i = 0u; i < n; i++) {
        if (tmp[i] != want) { all = 0u; break; }
    }
    free(tmp);
    return all;
}

/**
 * defrag-journal [--no-probe|--lie-offset|--stop-after-offset]
 *
 * **一次真实的日志区搬家 A→B + 50 层实测判据**（AC-70.11 的生产接线）：
 *   ① 三段日志区 P（父区）/ A（旧子区）/ B（新子区）全部来自**唯一权威**（70 分配器）；
 *   ② 用 50 公开写面建 P、A 两区，并在 P 的条目区追一条 `child_cluster = A`；
 *   ③ 搬家：给 B 建区头（generation 递增），再把 P 的条目改指 B
 *      （50 没有"就地改条目"的公开面 —— 只有 `head_patch_layer` 改层/世代 ——
 *        故按"重建条目区"表达这次改写：`head_init` 出空头 → `head_write` → 逐槽 `entry_append`）；
 *   ④ **50 公开读面**读回父条目 ⇒ 这是实测值（不是本工具自述）；
 *   ⑤ 实测值交给 `stfs_defrag_block_wired()`，按判据落"偏移更新 → 释放旧区"；
 *   ⑥ 终态观测：旧区 A 是否真的空闲、新区 B 是否在用、父条目是否指着 B。
 *
 * 负对照（都**非 0 退出**，且都能变红）：
 *   · `--no-probe`  ：拔掉探针 ⇒ `NOT_WIRED`，探针调用 0 次、旧区 A 一个簇都不放；
 *   · `--lie-offset`：谎报 `new_lba`（与 50 读回的值不符）⇒ `OFFSET_MISMATCH`，同样不放；
 *   · `--stop-after-offset`：逐点中断在"偏移已更新、旧区未释放"⇒ 必须自洽（非 0 退出）。
 */
static int cmd_defrag_journal(use_vol_t *v, uint32_t mode)
{
    stfs_journal_context_t jctx;
    stfs_journal_head_init_options_t io;
    stfs_journal_parent_entry_t ent;
    stfs_journal_head_prefix_t hp;
    stfs_defrag_request_t req;
    stfs_defrag_wiring_t wiring;
    stfs_defrag_result_t res;
    use_journal_probe_ctx_t pctx;
    stfs_cluster_state_t *zone_states = NULL;
    uint8_t *scratch = NULL;
    uint8_t *headbuf = NULL;
    stfs_cluster_t zp = 0u, za = 0u, zb = 0u;
    uint32_t slot = 0u, out_slot = 0u;
    uint32_t payload;
    uint64_t measured = 0u;
    uint64_t expect_rc = 0u;
    uint8_t consistent = 0u;
    uint8_t a_free = 0u, b_used = 0u;
    const char *mode_name;
    stfs_status_t rc;
    stfs_blk_status_t st = STFS_BLK_OK;
    int opened = 0;
    int bad = 0;

    mode_name = (mode == USE_DEFRAG_JOURNAL_NOPROBE) ? "no-probe" :
                (mode == USE_DEFRAG_JOURNAL_LIE) ? "lie-offset" :
                (mode == USE_DEFRAG_JOURNAL_STOP) ? "stop-after-offset" : "ok";
    printf("=== defrag-journal（日志区搬家 A→B：50 公开面真读真验 + 70-G 实测判据；"
           "mode=%s）===\n", mode_name);
    if (v->alloc.ready == 0u) {
        printf("defrag-journal: 分配器未就绪（R7：重建未收尾）⇒ FAILED\n");
        return 1;
    }
    payload = v->cluster_size - 8u;
    scratch = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(payload));
    headbuf = (uint8_t *)malloc((size_t)payload);
    zone_states = (stfs_cluster_state_t *)malloc(
                      (size_t)USE_JOURNAL_ZONE_CLUSTERS * sizeof(*zone_states));
    if (scratch == NULL || headbuf == NULL || zone_states == NULL) {
        fprintf(stderr, "宿主内存不足：日志搬家暂存区\n");
        free(scratch); free(headbuf); free(zone_states);
        return 1;
    }
    rc = use_journal_open(v, &jctx, scratch, STFS_JOURNAL_SCRATCH_BYTES(payload), 0u);
    rc_print("journal_open(rw)", rc);
    if (rc != STFS_OK) {
        free(scratch); free(headbuf); free(zone_states);
        return 1;
    }
    opened = 1;

    /* ① 三段日志区全部来自**唯一权威**（70 分配器）——不是本工具自己挑的空簇。 */
    rc = use_alloc_clusters((void *)v, USE_JOURNAL_ZONE_CLUSTERS,
                            (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL, &zp);
    if (rc == STFS_OK) {
        rc = use_alloc_clusters((void *)v, USE_JOURNAL_ZONE_CLUSTERS,
                                (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL, &za);
    }
    if (rc == STFS_OK) {
        rc = use_alloc_clusters((void *)v, USE_JOURNAL_ZONE_CLUSTERS,
                                (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL, &zb);
    }
    if (rc != STFS_OK) {
        printf("defrag-journal: 申请日志区失败 rc=%d (%s) ⇒ FAILED\n", (int)rc, rc_name(rc));
        bad = 1;
        goto out;
    }
    if (zp == za || zp == zb || za == zb) {
        printf("defrag-journal: 三段日志区重合（P=%u A=%u B=%u）⇒ FAILED\n",
               (unsigned)zp, (unsigned)za, (unsigned)zb);
        bad = 1;
        goto out;
    }
    printf("defrag_journal_zone: P=%u A=%u B=%u clusters=%u（三段均由 70 分配器发出）\n",
           (unsigned)zp, (unsigned)za, (unsigned)zb, (unsigned)USE_JOURNAL_ZONE_CLUSTERS);

    /* ② 建区（50 公开写面）：P = 根文件夹(1) 的 TOP 层；A = 子文件夹(101) 的 MIDDLE 层。 */
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    io.layer = STFS_JOURNAL_LAYER_TOP;
    io.folder_id = 1u;
    io.parent_folder_id = 0u;
    io.parent_slot = 0u;
    io.log_clusters = USE_JOURNAL_ZONE_CLUSTERS;
    io.entry_area_clusters = 1u;
    io.data_cluster = 0u;
    io.data_clusters = 1u;
    io.generation = 1u;
    memset(headbuf, 0, (size_t)payload);
    rc = stfs_journal_head_init(headbuf, payload, &io);
    if (rc == STFS_OK) {
        rc = stfs_journal_head_write(&jctx, zp, headbuf, payload);
    }
    rc_print("head_write(P)", rc);
    if (rc != STFS_OK) { bad = 1; goto out; }

    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    io.layer = STFS_JOURNAL_LAYER_MIDDLE;
    io.folder_id = 101u;
    io.parent_folder_id = 1u;
    io.parent_slot = 0u;
    io.log_clusters = USE_JOURNAL_ZONE_CLUSTERS;
    io.entry_area_clusters = 1u;
    io.data_cluster = 0u;
    io.data_clusters = 1u;
    io.generation = 1u;
    memset(headbuf, 0, (size_t)payload);
    rc = stfs_journal_head_init(headbuf, payload, &io);
    if (rc == STFS_OK) {
        rc = stfs_journal_head_write(&jctx, za, headbuf, payload);
    }
    rc_print("head_write(A)", rc);
    if (rc != STFS_OK) { bad = 1; goto out; }

    /* ③ 父条目：`child_cluster = A`（"子日志区在 A 簇"）——这就是那个"偏移"。 */
    memset(&ent, 0, sizeof(ent));
    ent.child_cluster = za;
    ent.length_clusters = (uint32_t)USE_JOURNAL_ZONE_CLUSTERS;
    ent.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
    ent.type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    out_slot = 0xFFFFFFFFu;
    rc = stfs_journal_entry_append(&jctx, zp, &ent, &out_slot);
    rc_print("entry_append(P,→A)", rc);
    if (rc != STFS_OK) { bad = 1; goto out; }
    slot = out_slot;
    printf("defrag_journal_build: parent=%u slot=%u child_cluster=%u length=%u "
           "state=%u type=%u\n",
           (unsigned)zp, (unsigned)slot, (unsigned)ent.child_cluster,
           (unsigned)ent.length_clusters, (unsigned)ent.state, (unsigned)ent.type);

    /* ④ 搬家：B 区建头（同一子文件夹 101，世代递增），再把 P 的条目改指 B。 */
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    io.layer = STFS_JOURNAL_LAYER_MIDDLE;
    io.folder_id = 101u;
    io.parent_folder_id = 1u;
    io.parent_slot = 0u;
    io.log_clusters = USE_JOURNAL_ZONE_CLUSTERS;
    io.entry_area_clusters = 1u;
    io.data_cluster = 0u;
    io.data_clusters = 1u;
    io.generation = 2u;
    memset(headbuf, 0, (size_t)payload);
    rc = stfs_journal_head_init(headbuf, payload, &io);
    if (rc == STFS_OK) {
        rc = stfs_journal_head_write(&jctx, zb, headbuf, payload);
    }
    rc_print("head_write(B)", rc);
    if (rc != STFS_OK) { bad = 1; goto out; }

    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    io.layer = STFS_JOURNAL_LAYER_TOP;
    io.folder_id = 1u;
    io.parent_folder_id = 0u;
    io.parent_slot = 0u;
    io.log_clusters = USE_JOURNAL_ZONE_CLUSTERS;
    io.entry_area_clusters = 1u;
    io.data_cluster = 0u;
    io.data_clusters = 1u;
    io.generation = 2u;
    memset(headbuf, 0, (size_t)payload);
    rc = stfs_journal_head_init(headbuf, payload, &io);
    if (rc == STFS_OK) {
        rc = stfs_journal_head_write(&jctx, zp, headbuf, payload);
    }
    rc_print("head_write(P rebase)", rc);
    if (rc != STFS_OK) { bad = 1; goto out; }

    memset(&ent, 0, sizeof(ent));
    ent.child_cluster = zb;                    /* ← 搬家后的新位置 */
    ent.length_clusters = (uint32_t)USE_JOURNAL_ZONE_CLUSTERS;
    ent.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
    ent.type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    out_slot = 0xFFFFFFFFu;
    rc = stfs_journal_entry_append(&jctx, zp, &ent, &out_slot);
    rc_print("entry_append(P,→B)", rc);
    if (rc != STFS_OK) { bad = 1; goto out; }
    if (out_slot != slot) {
        printf("defrag-journal: 改指后落位槽位变了（%u→%u）⇒ 实测面不成立 ⇒ FAILED\n",
               (unsigned)slot, (unsigned)out_slot);
        bad = 1;
        goto out;
    }
    printf("defrag_journal_relocate: parent=%u slot=%u child_cluster %u → %u"
           "（B 区头 generation=2）\n",
           (unsigned)zp, (unsigned)slot, (unsigned)za, (unsigned)zb);

    /* ⑤ 50 公开读面读回父条目 ⇒ 本工具的"盘上真相"打印（探针随后自己再读一遍）。 */
    memset(&hp, 0, sizeof(hp));
    memset(&ent, 0, sizeof(ent));
    rc = stfs_journal_head_read(&jctx, zp, headbuf, payload, &hp);
    if (rc == STFS_OK) {
        rc = stfs_journal_entry_read(&jctx, zp, headbuf, payload, slot, &ent);
    }
    rc_print("entry_read(P, slot)", rc);
    if (rc != STFS_OK) { bad = 1; goto out; }
    measured = (uint64_t)ent.child_cluster;
    printf("journal_measure(50): parent=%u slot=%u child_cluster=%llu layer=%u folder_id=%u "
           "generation=%llu entries=%u\n",
           (unsigned)zp, (unsigned)slot, (unsigned long long)measured,
           (unsigned)hp.layer, (unsigned)hp.folder_id,
           (unsigned long long)hp.generation, (unsigned)hp.entry_count);

    /* ⑥ 实测值交给 70-G：**只有实测成立**才落"偏移更新 → 释放旧区"。 */
    memset(&req, 0, sizeof(req));
    req.kind = STFS_VOLUME_DATA;
    req.file_id = (uint64_t)zp;
    req.old_lba = (uint64_t)za;
    req.new_lba = (uint64_t)zb;
    if (mode == USE_DEFRAG_JOURNAL_LIE) {
        req.new_lba = (uint64_t)zb + 4096u;    /* 谎报目标：与 50 读回的值不符 */
    }
    req.old_block_states = zone_states;
    req.old_block_clusters = USE_JOURNAL_ZONE_CLUSTERS;
    req.is_kernel_file = 0u;
    req.allow_kernel_file_move = 1u;
    req.enforce_kernel_gate = 1u;
    req.stop_after_offset_update =
        (uint8_t)((mode == USE_DEFRAG_JOURNAL_STOP) ? 1u : 0u);
    if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), (uint64_t)za,
                              USE_JOURNAL_ZONE_CLUSTERS, zone_states) != STFS_BLK_OK) {
        printf("defrag-journal: 读不到旧区 A 的占用表 ⇒ FAILED\n");
        bad = 1;
        goto out;
    }

    memset(&pctx, 0, sizeof(pctx));
    pctx.jctx = &jctx;
    pctx.parent_cluster = zp;
    pctx.slot = slot;
    pctx.headbuf = headbuf;
    pctx.head_bytes = payload;

    memset(&wiring, 0, sizeof(wiring));
    wiring.struct_size = (uint32_t)sizeof(wiring);
    wiring.reserved0 = 0u;
    wiring.offset_probe = NULL;
    wiring.offset_probe_cookie = NULL;
    if (mode != USE_DEFRAG_JOURNAL_NOPROBE) {
        wiring.offset_probe = use_probe_journal_child;
        wiring.offset_probe_cookie = &pctx;
    }

    memset(&res, 0, sizeof(res));
    st = stfs_defrag_block_wired(&req, &wiring, &res);
    printf("defrag_wired: rc=%d probe_calls=%llu measured=%u self_reported=%u "
           "offset_cluster=%llu matches=%u trace.count=%llu seq=(%llu,%llu) "
           "released=%u migrated=%u interrupted=%u\n",
           (int)st, (unsigned long long)res.offset_probe_calls,
           (unsigned)res.offset_measured, (unsigned)res.offset_self_reported,
           (unsigned long long)res.offset_cluster, (unsigned)res.offset_matches_new,
           (unsigned long long)res.trace.count,
           (unsigned long long)res.trace.offset_update_seq,
           (unsigned long long)res.trace.free_old_seq,
           (unsigned)res.old_block_released, (unsigned)res.migrated,
           (unsigned)res.interrupted);

    expect_rc = (mode == USE_DEFRAG_JOURNAL_NOPROBE) ? (uint64_t)STFS_BLK_ERR_NOT_WIRED :
                (mode == USE_DEFRAG_JOURNAL_LIE) ? (uint64_t)STFS_BLK_ERR_OFFSET_MISMATCH :
                (uint64_t)STFS_BLK_OK;
    if ((uint64_t)st != expect_rc) {
        printf("  expect: rc 应为 %llu，实际 %d ⇒ 判据不符\n",
               (unsigned long long)expect_rc, (int)st);
        bad = 1;
    }

    /* ⑦ **真的释放旧区 A 只发生在实测成立之后**（70 只下判据；动作由宿主执行）。 */
    if (mode == USE_DEFRAG_JOURNAL_OK && st == STFS_BLK_OK) {
        rc = use_free_clusters((void *)v, za, USE_JOURNAL_ZONE_CLUSTERS);
        rc_print("release(A)", rc);
        if (rc != STFS_OK) { bad = 1; }
    }

    /* ⑧ 终态观测（唯一权威 = 70 分配器 + 50 读回），并喂给自洽判据 */
    a_free = use_range_all(v, za, USE_JOURNAL_ZONE_CLUSTERS, STFS_CLUSTER_FREE);
    b_used = use_range_all(v, zb, USE_JOURNAL_ZONE_CLUSTERS, STFS_CLUSTER_USED);
    printf("defrag_journal_observe: A=[%u,%u) free=%u  B=[%u,%u) used=%u  "
           "parent_entry_child=%llu（50 读回）\n",
           (unsigned)za, (unsigned)(za + USE_JOURNAL_ZONE_CLUSTERS), (unsigned)a_free,
           (unsigned)zb, (unsigned)(zb + USE_JOURNAL_ZONE_CLUSTERS), (unsigned)b_used,
           (unsigned long long)measured);
    if (stfs_defrag_state_consistent(&res, &consistent) != STFS_BLK_OK) {
        consistent = 0u;
    }
    printf("defrag_journal_consistent: old_block_released=%u offset_points_to_new=%u ⇒ ok=%u\n",
           (unsigned)res.old_block_released, (unsigned)res.offset_points_to_new,
           (unsigned)consistent);

    if (mode == USE_DEFRAG_JOURNAL_OK) {
        if (measured != (uint64_t)zb || a_free == 0u || b_used == 0u ||
            res.old_block_released == 0u || res.trace.count != 2u ||
            res.trace.offset_update_seq != 1u || res.trace.free_old_seq != 2u ||
            res.offset_measured == 0u || res.offset_matches_new == 0u ||
            res.offset_self_reported != 0u || res.offset_probe_calls != 1u ||
            pctx.calls != 1u || consistent == 0u) {
            bad = 1;
        }
    } else if (mode == USE_DEFRAG_JOURNAL_NOPROBE) {
        if (a_free != 0u || res.old_block_released != 0u || res.trace.count != 0u ||
            res.offset_probe_calls != 0u || pctx.calls != 0u || res.migrated != 0u) {
            bad = 1;
        }
    } else if (mode == USE_DEFRAG_JOURNAL_LIE) {
        if (a_free != 0u || res.old_block_released != 0u || res.trace.count != 0u ||
            res.offset_measured == 0u || res.offset_matches_new != 0u ||
            res.offset_cluster != measured) {
            bad = 1;
        }
    } else { /* USE_DEFRAG_JOURNAL_STOP：偏移已更新、旧区未释放 ⇒ 必须自洽 */
        if (measured != (uint64_t)zb || a_free != 0u || res.old_block_released != 0u ||
            res.interrupted == 0u || res.trace.count != 1u ||
            res.trace.offset_update_seq != 1u || res.trace.free_old_seq != 0u ||
            res.offset_measured == 0u || res.offset_probe_calls != 1u ||
            consistent == 0u) {
            bad = 1;
        }
    }

    /* 清场：P / B 是本工具造的**演练区**（不属于任何真实主体）⇒ 演练完归还。
     * A 只在正片里归还过；负对照/中断下**故意不归还** —— 那正是"一个簇都不放"的可观测后果。 */
    (void)use_free_clusters((void *)v, zp, USE_JOURNAL_ZONE_CLUSTERS);
    (void)use_free_clusters((void *)v, zb, USE_JOURNAL_ZONE_CLUSTERS);

out:
    if (opened != 0) {
        stfs_journal_close(&jctx);
    }
    free(scratch);
    free(headbuf);
    free(zone_states);
    printf("defrag_journal_result: %s mode=%s rc=%d expect_rc=%llu observe_A_free=%u "
           "released=%u measured=%llu\n",
           (bad != 0) ? "FAILED" :
             (mode == USE_DEFRAG_JOURNAL_OK) ? "OK" :
             (mode == USE_DEFRAG_JOURNAL_STOP) ? "INTERRUPTED-AS-DESIGNED" :
             "REFUSED-AS-DESIGNED",
           mode_name, (int)st, (unsigned long long)expect_rc, (unsigned)a_free,
           (unsigned)res.old_block_released, (unsigned long long)measured);
    return (bad == 0 && mode == USE_DEFRAG_JOURNAL_OK) ? 0 : 1;
}

/**
 * defrag <path> [--no-probe] —— **块级整理触发面**（70-G 实测判据 + 真实重布局 + 终态观测）。
 *
 * 四步，每步都有真凭据（不编数字）：
 *   ① 真实重布局：整文件读回 → 整写重写（40 `file_data_relayout`：新链 + 提交后释放
 *      旧链）⇒ 段数（runs）前后对比 + 内容 CRC32C 前后一致（整理不许改数据）。
 *   ② 70-G **实测**判据：把该文件**对象簇区间**的真实占用表 + "搬家前后目标"交给
 *      `stfs_defrag_block_wired()`；探针**真查一次 40 公开面**（主体表行 `obj_cluster`）
 *      得到"偏移现在指向哪一簇"⇒ 只有实测值等于目标新簇才落
 *      "偏移更新（seq=1）→ 释放旧块（seq=2）"；测不到 ⇒ `NOT_WIRED`、
 *      测到不符 ⇒ `OFFSET_MISMATCH`，两种都**一个簇都不放**（旧块绝不放走）。
 *      可引导卷上的内核文件是硬闸门（本工具按数据盘 kind=0、is_kernel_file=0 如实带出）。
 *   ③ 终态观测（用**唯一权威**=包 70 分配器回答）：旧对象区间必须已回到"空闲"
 *      （旧块已释放）、新对象区间必须"已用"（偏移已指向新块）⇒ 把这两个观测喂给
 *      `stfs_defrag_state_consistent` 复核（旧块已释放 ⇒ 偏移必须指向新块）。
 *   ④ `--no-probe` 负对照：拔掉探针 ⇒ 必须 `NOT_WIRED` 且**一个簇都不放**、非 0 退出。
 * ⚠️ **两动作的先后**由 40 的提交序 + 70-G 的实测判据共同保证；本工具只能观测提交后的
 *    终态 ⇒ 顺序判据（`stfs_defrag_trace_order_ok`）的机器证据在包内用例（AC-70.11）；
 *    这里如实说明，不冒充"测到了顺序"。
 */
static int cmd_defrag(use_vol_t *v, const char *path, uint32_t no_probe)
{
    stfs_handle_t parent;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_dir_entry_t ent;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    const stfs_meta_subject_entry_t *e_before = NULL;
    const stfs_meta_subject_entry_t *e_after = NULL;
    stfs_defrag_request_t req;
    stfs_defrag_wiring_t wiring;
    stfs_defrag_result_t res;
    stfs_defrag_result_t obs;
    use_subject_probe_ctx_t pctx;
    stfs_blk_status_t st;
    stfs_cluster_state_t *old_states = NULL;
    stfs_cluster_state_t *chk = NULL;
    uint8_t out[8];
    uint8_t *buf = NULL;
    uint32_t out_len;
    uint32_t runs_before = 0u, blocks_before = 0u, runs_after = 0u, blocks_after = 0u;
    uint32_t crc_before = 0u, crc_after = 0u;
    uint64_t old_obj = 0u, new_obj = 0u;
    uint32_t old_n = 0u, new_n = 0u;
    uint32_t i;
    uint8_t old_free = 0u;
    uint8_t new_used = 0u;
    uint8_t consistent = 0u;
    stfs_status_t rc;
    int bad = 0;

    printf("=== defrag（块级整理：真实重布局 + 70-G 实测判据 + 终态观测；no_probe=%u）===\n",
           (unsigned)no_probe);
    rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
    if (rc != STFS_OK) {
        printf("defrag %s: 路径解析失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        return 1;
    }
    memset(&ent, 0, sizeof(ent));
    rc = dir_find(v, parent, leaf, &ent, NULL, 0u);
    if (rc != STFS_OK || ent.class_ == 1u) {
        printf("defrag %s: 未找到或为目录（rc=%d class=%u；目录整理=墓碑压实，40 无公开面）\n",
               path, (int)rc, (unsigned)ent.class_);
        return 1;
    }
    memset(&at, 0, sizeof(at));
    rc = file_open_exist(v, parent, leaf, &h, &at);
    if (rc != STFS_OK) {
        rc_print("file_open", rc);
        return 1;
    }
    if (at.size_bytes > USE_FILE_MAX_BYTES) {
        printf("defrag %s: size=%llu 超本工具缓冲上限 %u B（如实拒绝；实现侧无此上限）\n",
               path, (unsigned long long)at.size_bytes, (unsigned)USE_FILE_MAX_BYTES);
        use_close_file(h);
        return 1;
    }
    e_before = subject_find(v, &at.subject);
    if (e_before == NULL || e_before->obj_clusters == 0u) {
        printf("defrag %s: 主体表里找不到该文件的对象（kind=%u a=%llu）⇒ 无块可整理\n",
               path, (e_before != NULL) ? (unsigned)e_before->subject.kind : 0u,
               (unsigned long long)at.subject.a);
        use_close_file(h);
        return 1;
    }
    old_obj = (uint64_t)e_before->obj_cluster;
    old_n = e_before->obj_clusters;
    old_states = (stfs_cluster_state_t *)malloc((size_t)old_n * sizeof(*old_states));
    if (old_states == NULL) {
        use_close_file(h);
        fprintf(stderr, "宿主内存不足：对象占用表\n");
        return 1;
    }
    if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), old_obj, old_n, old_states) != STFS_BLK_OK) {
        printf("defrag: 对象区间 [%llu,%llu) 越分配器管辖范围 ⇒ 如实拒绝\n",
               (unsigned long long)old_obj, (unsigned long long)(old_obj + old_n));
        free(old_states);
        use_close_file(h);
        return 1;
    }
    printf("defrag: subject(kind=%u a=%llu) obj=[%llu, %llu) size=%llu bytes\n",
           (unsigned)e_before->subject.kind, (unsigned long long)e_before->subject.a,
           (unsigned long long)old_obj, (unsigned long long)(old_obj + old_n),
           (unsigned long long)at.size_bytes);
    /* ① 先真实重布局、再落 70-G 实测判据（见下方 ② 之前的注释）。
     *    这里先把旧区间的真实占用表读出来（判据落地时用它把旧区间如实抹成空闲）。 */
    /* ② 真实重布局（整链读回 + 重写 ⇒ 40 提交后释放旧链） */
    memset(out, 0, sizeof(out));
    out_len = (uint32_t)sizeof(out);
    rc = stfs_meta_file_ioctl(v->volume, h, (uint32_t)STFS_META_IOCTL_FILE_EXTENTS,
                              NULL, 0u, out, &out_len);
    if (rc == STFS_OK && out_len >= 8u) {
        runs_before = use_rd32(out);
        blocks_before = use_rd32(out + 4u);
    }
    if (at.size_bytes != 0u) {
        stfs_buffer_segment_t seg;
        stfs_read_options_t ro;
        stfs_read_result_t rr;
        stfs_write_options_t wo;
        stfs_write_result_t wr;

        buf = (uint8_t *)malloc((size_t)at.size_bytes);
        if (buf == NULL) {
            free(old_states);
            use_close_file(h);
            fprintf(stderr, "宿主内存不足：%llu B\n", (unsigned long long)at.size_bytes);
            return 1;
        }
        memset(&seg, 0, sizeof(seg));
        seg.offset = 0u;
        seg.length = at.size_bytes;
        memset(&ro, 0, sizeof(ro));
        ro.struct_size = (uint32_t)sizeof(ro);
        ro.handle = h;
        ro.offset = 0u;
        ro.base = buf;
        ro.segment_count = 1u;
        ro.segments = &seg;
        ro.allow_partial = 0u;
        memset(&rr, 0, sizeof(rr));
        rr.struct_size = (uint32_t)sizeof(rr);
        rc = stfs_meta_file_read(v->volume, &ro, &rr);
        rc_print("file_read(before)", rc);
        if (rc != STFS_OK || rr.bytes_read != at.size_bytes) {
            bad = 1;
        } else {
            crc_before = stfs_sp_crc32c(buf, (size_t)at.size_bytes);
            memset(&wo, 0, sizeof(wo));
            wo.struct_size = (uint32_t)sizeof(wo);
            wo.handle = h;
            wo.offset = 0u;
            wo.base = buf;
            wo.segment_count = 1u;
            wo.segments = &seg;
            memset(&wr, 0, sizeof(wr));
            wr.struct_size = (uint32_t)sizeof(wr);
            rc = stfs_meta_file_write(v->volume, &wo, &wr);
            rc_print("file_write(重布局)", rc);
            if (rc != STFS_OK || wr.bytes_written != at.size_bytes) {
                bad = 1;
            }
        }
    }
    use_close_file(h);
    h = STFS_HANDLE_INVALID;
    if (bad != 0) {
        free(buf);
        free(old_states);
        printf("defrag_result: FAILED（读写阶段）\n");
        return 1;
    }
    /* 重开读回：段数 after + CRC 复算（整理不许改数据） */
    memset(&at, 0, sizeof(at));
    rc = file_open_exist(v, parent, leaf, &h, &at);
    if (rc != STFS_OK) {
        rc_print("file_open(after)", rc);
        free(buf);
        free(old_states);
        return 1;
    }
    memset(out, 0, sizeof(out));
    out_len = (uint32_t)sizeof(out);
    rc = stfs_meta_file_ioctl(v->volume, h, (uint32_t)STFS_META_IOCTL_FILE_EXTENTS,
                              NULL, 0u, out, &out_len);
    if (rc == STFS_OK && out_len >= 8u) {
        runs_after = use_rd32(out);
        blocks_after = use_rd32(out + 4u);
    }
    if (at.size_bytes != 0u && buf != NULL) {
        int vbad = use_verify_content_crc(v, h, at.size_bytes, crc_before, &crc_after);

        if (vbad < 0) {
            use_close_file(h);
            free(buf);
            free(old_states);
            return 1;
        }
        if (vbad != 0) {
            bad = 1;
        }
    }
    e_after = subject_find(v, &at.subject);
    use_close_file(h);
    free(buf);
    /* ③ 终态观测：旧块是否已释放 / 偏移是否指向新块（都由分配器这一唯一权威回答） */
    if (e_after == NULL || e_after->obj_clusters == 0u) {
        printf("defrag: 重布局后主体表里找不到该文件的对象 ⇒ FAILED\n");
        free(old_states);
        return 1;
    }
    new_obj = (uint64_t)e_after->obj_cluster;
    new_n = e_after->obj_clusters;
    /* ① 70-G **实测**判据。为什么必须放在真实重布局**之后**：判据要问的是
     *    "偏移现在指向哪一簇"，而目标新簇（new_lba）在重布局前还不存在 ⇒
     *    只有先算出 new_lba 再实测，"实测值 != new_lba"才是一个真能变红的情形。
     *    `--no-probe`（拔掉探针）⇒ NOT_WIRED；实测不符 ⇒ OFFSET_MISMATCH；
     *    两者都让本工具**不承认这次整理完成**（非 0 退出）。 */
    memset(&req, 0, sizeof(req));
    req.kind = STFS_VOLUME_DATA;          /* 数据盘：内核文件也可迁；本工具 file 非内核 */
    req.file_id = (uint64_t)e_after->subject.a;
    req.old_lba = old_obj;
    req.new_lba = new_obj;                /* 目标位置不由本工具定（几何归 30/40） */
    req.old_block_states = old_states;
    req.old_block_clusters = (uint64_t)old_n;
    req.is_kernel_file = 0u;
    req.allow_kernel_file_move = 1u;
    req.enforce_kernel_gate = 1u;
    req.stop_after_offset_update = 0u;

    memset(&pctx, 0, sizeof(pctx));
    pctx.v = v;
    pctx.key = &at.subject;
    memset(&wiring, 0, sizeof(wiring));
    wiring.struct_size = (uint32_t)sizeof(wiring);
    wiring.reserved0 = 0u;
    wiring.offset_probe = (no_probe != 0u) ? NULL : use_probe_subject_offset;
    wiring.offset_probe_cookie = (no_probe != 0u) ? NULL : (void *)&pctx;

    memset(&res, 0, sizeof(res));
    st = stfs_defrag_block_wired(&req, &wiring, &res);
    printf("defrag_wired: rc=%d probe_calls=%llu measured=%u self_reported=%u "
           "offset_cluster=%llu new_obj=%llu matches=%u trace.count=%llu "
           "seq=(%llu,%llu) released=%u migrated=%u interrupted=%u no_move=%u\n",
           (int)st, (unsigned long long)res.offset_probe_calls,
           (unsigned)res.offset_measured, (unsigned)res.offset_self_reported,
           (unsigned long long)res.offset_cluster, (unsigned long long)new_obj,
           (unsigned)res.offset_matches_new, (unsigned long long)res.trace.count,
           (unsigned long long)res.trace.offset_update_seq,
           (unsigned long long)res.trace.free_old_seq,
           (unsigned)res.old_block_released, (unsigned)res.migrated,
           (unsigned)res.interrupted, (unsigned)((new_obj == old_obj) ? 1u : 0u));
    if (st != STFS_BLK_OK) {
        printf("  defrag_wired: 实测判据未成立（rc=%d）⇒ 不承认这次整理完成\n", (int)st);
        bad = 1;
    } else if (res.offset_measured == 0u || res.offset_matches_new == 0u ||
               res.offset_self_reported != 0u || res.offset_probe_calls != 1u ||
               res.trace.count != 2u || res.trace.offset_update_seq != 1u ||
               res.trace.free_old_seq != 2u || res.old_block_released == 0u) {
        printf("  defrag_wired: 判据字段不自洽（measured=%u matches=%u self=%u calls=%llu）\n",
               (unsigned)res.offset_measured, (unsigned)res.offset_matches_new,
               (unsigned)res.offset_self_reported,
               (unsigned long long)res.offset_probe_calls);
        bad = 1;
    } else if (no_probe != 0u) {
        printf("  defrag_wired: --no-probe 却报实测成立 ⇒ 负对照不成立\n");
        bad = 1;
    }
    /* 说明（不冒充）：文件路径下"旧链释放"发生在 40 的提交里（先换指针、后释放旧链），
     * 本工具无法把它挪到 70 之后 ⇒ 这里 70 的实测判据承担的是**完成条件**：
     * 偏移没被实测确认指向新块，就不承认整理完成。而"判据真的决定了旧区何时释放"
     * 这一条由 `defrag-journal` 演示（那里旧区 A 的释放在 70 判据之后由本工具执行）。 */
    chk = (stfs_cluster_state_t *)malloc((size_t)((old_n > new_n) ? old_n : new_n) *
                                         sizeof(*chk));
    if (chk == NULL) {
        free(old_states);
        return 1;
    }
    if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), old_obj, old_n, chk) == STFS_BLK_OK) {
        old_free = 1u;
        for (i = 0u; i < old_n; i++) {
            if (chk[i] != STFS_CLUSTER_FREE) { old_free = 0u; }
        }
    }
    if (stfs_blk_alloc_states(USE_ALLOC_CTX(v), new_obj, new_n, chk) == STFS_BLK_OK) {
        new_used = 1u;
        for (i = 0u; i < new_n; i++) {
            if (chk[i] != STFS_CLUSTER_USED) { new_used = 0u; }
        }
    }
    free(chk);
    free(old_states);
    printf("defrag_observe: old_obj=[%llu,%llu) free=%u  new_obj=[%llu,%llu) used=%u  "
           "moved=%u\n",
           (unsigned long long)old_obj, (unsigned long long)(old_obj + old_n),
           (unsigned)old_free, (unsigned long long)new_obj,
           (unsigned long long)(new_obj + new_n), (unsigned)new_used,
           (unsigned)((new_obj != old_obj) ? 1u : 0u));
    /* 把观测喂给 70-E 的自洽判据：旧块已释放 ⇒ 偏移必须已指向新块。 */
    memset(&obs, 0, sizeof(obs));
    obs.old_lba = old_obj;
    obs.new_lba = new_obj;
    obs.old_block_released = old_free;
    obs.old_block_readable = (old_free != 0u) ? 0u : 1u;   /* 未释放即仍占着（可读） */
    obs.offset_points_to_new = (uint8_t)((new_obj != old_obj && new_used != 0u) ? 1u : 0u);
    obs.migrated = (uint8_t)((new_obj != old_obj) ? 1u : 0u);
    if (stfs_defrag_state_consistent(&obs, &consistent) != STFS_BLK_OK) {
        bad = 1;
    }
    printf("defrag_consistent: old_block_released=%u offset_points_to_new=%u ⇒ ok=%u\n",
           (unsigned)obs.old_block_released, (unsigned)obs.offset_points_to_new,
           (unsigned)consistent);
    if (consistent == 0u) {
        bad = 1;
    }
    if (runs_after > runs_before) {
        printf("  runs 增多（%u→%u）：整理方向错误\n",
               (unsigned)runs_before, (unsigned)runs_after);
        bad = 1;
    }
    printf("defrag: %s size=%llu runs %u→%u blocks %u→%u old_released=%u new_used=%u\n",
           path, (unsigned long long)at.size_bytes, (unsigned)runs_before, (unsigned)runs_after,
           (unsigned)blocks_before, (unsigned)blocks_after,
           (unsigned)old_free, (unsigned)new_used);
    printf("defrag_result: %s migrated=%u old_obj=%llu new_obj=%llu crc32c=0x%08X\n",
           (bad == 0) ? "OK" : "FAILED", (unsigned)((new_obj != old_obj) ? 1u : 0u),
           (unsigned long long)old_obj, (unsigned long long)new_obj, (unsigned)crc_after);
    return (bad == 0) ? 0 : 1;
}

/* ==========================================================================
 * B4-①：`snapshot` 子命令 —— 快照的建/列/查/销 + 克隆成子卷
 *
 * 为什么需要它：快照在 40 的实现面早已齐备，但**CLI 全表里没有入口**
 * （盘点 §① 的第三处缺口）⇒ "一条命令能挂快照并读回文件"跑不通。
 * 挂载侧入口是全局参数 `--snapshot <id>` / `--subvol <id>`（见 vol_mount）。
 *
 * 帮助口径：本子命令操作**活动层**（建/销快照是卷级动作），因此显式忽略
 * `--snapshot/--subvol`；如果用户同时给了视图参数，如实提示而不是默默两件事都做。
 * ========================================================================== */
static int cmd_snapshot(use_vol_t *v, const char *action, const char *a1,
                        const char *a2, const char *a3)
{
    stfs_status_t rc;

    if (g_view_snapshot != 0u || g_view_subvol != 0u) {
        fprintf(stderr,
                "snapshot: 建/销/列快照发生在**活动层**，不能与 --snapshot/--subvol 同用\n");
        return 2;
    }
    if (action == NULL) {
        fprintf(stderr,
                "用法: snapshot list | create <name> | info <id> | destroy <id> | "
                "clone <snap-id> <subvol-name> [full|cow] | subvols\n");
        return 2;
    }
    if (strcmp(action, "list") == 0) {
        stfs_snapshot_id_t ids[32];
        uint32_t n = 32u;
        uint32_t i;

        memset(ids, 0, sizeof(ids));
        rc = stfs_meta_snapshot_list(v->volume, ids, &n);
        printf("snapshot list: rc=%d (%s) count=%u\n", (int)rc, rc_name(rc), (unsigned)n);
        for (i = 0u; i < n; i++) {
            stfs_meta_snapshot_entry_t e;

            memset(&e, 0, sizeof(e));
            if (stfs_meta_snapshot_info(v->volume, ids[i], &e) == STFS_OK) {
                printf("  id=%llu name=\"%s\" parent=%llu subvol=%llu root_cluster=%llu "
                       "root_clusters=%u epoch=%llu active=%u\n",
                       (unsigned long long)e.id, e.name,
                       (unsigned long long)e.parent, (unsigned long long)e.subvol,
                       (unsigned long long)e.root_cluster, (unsigned)e.root_clusters,
                       (unsigned long long)e.epoch, (unsigned)e.active);
            } else {
                printf("  id=%llu (info 失败)\n", (unsigned long long)ids[i]);
            }
        }
        return (rc == STFS_OK) ? 0 : 1;
    }
    if (strcmp(action, "create") == 0 && a1 != NULL) {
        stfs_meta_snapshot_result_t res;
        stfs_snapshot_id_t id = 0u;

        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        rc = stfs_meta_snapshot_create(v->volume, a1, 0u, 0u, 0u, &id, &res);
        printf("snapshot create: name=\"%s\" id=%llu root_cluster=%llu root_clusters=%u "
               "copied_bytes=%u clusters_allocated=%u rc=%d (%s)\n",
               a1, (unsigned long long)id, (unsigned long long)res.root_cluster,
               (unsigned)res.root_clusters, (unsigned)res.copied_bytes,
               (unsigned)res.clusters_allocated, (int)rc, rc_name(rc));
        return (rc == STFS_OK) ? 0 : 1;
    }
    if (strcmp(action, "info") == 0 && a1 != NULL) {
        stfs_meta_snapshot_entry_t e;

        memset(&e, 0, sizeof(e));
        rc = stfs_meta_snapshot_info(v->volume, (stfs_snapshot_id_t)strtoull(a1, NULL, 10),
                                     &e);
        printf("snapshot info: id=%llu name=\"%s\" parent=%llu subvol=%llu epoch=%llu "
               "root_cluster=%llu root_clusters=%u writable=%u active=%u rc=%d (%s)\n",
               (unsigned long long)e.id, e.name, (unsigned long long)e.parent,
               (unsigned long long)e.subvol, (unsigned long long)e.epoch,
               (unsigned long long)e.root_cluster, (unsigned)e.root_clusters,
               (unsigned)e.writable, (unsigned)e.active, (int)rc, rc_name(rc));
        return (rc == STFS_OK) ? 0 : 1;
    }
    if (strcmp(action, "destroy") == 0 && a1 != NULL) {
        rc = stfs_meta_snapshot_destroy(v->volume,
                                        (stfs_snapshot_id_t)strtoull(a1, NULL, 10));
        printf("snapshot destroy: id=%s rc=%d (%s)\n", a1, (int)rc, rc_name(rc));
        return (rc == STFS_OK) ? 0 : 1;
    }
    if (strcmp(action, "clone") == 0 && a1 != NULL && a2 != NULL) {
        stfs_meta_clone_result_t cres;
        uint32_t mode = (g_clone_full != 0u) ? (uint32_t)STFS_CLONE_FULL
                                             : (uint32_t)STFS_CLONE_COW;

        (void)a3;
        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        rc = stfs_meta_snapshot_clone(v->volume,
                                     (stfs_snapshot_id_t)strtoull(a1, NULL, 10), a2, mode,
                                     NULL, &cres);
        printf("snapshot clone: snap=%s subvol_name=\"%s\" mode=%u subvol=%llu "
               "copied_clusters=%u shared_clusters=%u rc=%d (%s)\n",
               a1, a2, (unsigned)mode, (unsigned long long)cres.subvol,
               (unsigned)cres.copied_clusters, (unsigned)cres.shared_clusters, (int)rc,
               rc_name(rc));
        return (rc == STFS_OK) ? 0 : 1;
    }
    if (strcmp(action, "subvols") == 0) {
        stfs_subvol_id_t ids[32];
        uint32_t n = 32u;
        uint32_t i;

        memset(ids, 0, sizeof(ids));
        rc = stfs_meta_subvol_list(v->volume, ids, &n);
        printf("subvol list: rc=%d (%s) count=%u\n", (int)rc, rc_name(rc), (unsigned)n);
        for (i = 0u; i < n; i++) {
            printf("  subvol id=%llu\n", (unsigned long long)ids[i]);
        }
        return (rc == STFS_OK) ? 0 : 1;
    }
    fprintf(stderr, "snapshot: 未知动作 %s（list|create|info|destroy|clone|subvols）\n",
            action);
    return 2;
}

/* ==========================================================================
 * B4-②：undelete / recycle 子命令
 *
 * 为什么必须有 CLI：裁定要求"期满或手动清空才真正落盘回收"，这是个**可操作性**
 * 语义（谁在什么时候把它清空）。只有实现侧接口而没有操作面，等于把回收站的开关
 * 藏进库内部。
 * ========================================================================== */
static int cmd_undelete(use_vol_t *v, const char *path)
{
    stfs_handle_t parent = STFS_HANDLE_INVALID;
    char leaf[STFS_META_MAX_NAME_BYTES + 2u];
    stfs_meta_recycle_entry_t e;
    stfs_status_t rc;

    rc = path_resolve(v, path, &parent, leaf, (uint32_t)sizeof(leaf));
    if (rc != STFS_OK) {
        printf("undelete %s: 路径解析失败 rc=%d (%s)\n", path, (int)rc, rc_name(rc));
        return 1;
    }
    memset(&e, 0, sizeof(e));
    e.struct_size = (uint32_t)sizeof(e);
    rc = stfs_meta_dir_undelete(v->volume, parent, leaf, 0u, &e);
    printf("undelete %-24s rc=%d (%s) name=[%s] subject={kind=%u a=%u b=%u} deleted_at_ns=%llu\n",
           path, (int)rc, rc_name(rc), e.name, (unsigned)e.subject.kind,
           (unsigned)e.subject.a, (unsigned)e.subject.b,
           (unsigned long long)e.deleted_at_ns);
    return (rc == STFS_OK) ? 0 : 1;
}

static int cmd_recycle(use_vol_t *v, const char *action)
{
    stfs_meta_recycle_result_t res;
    stfs_meta_recycle_entry_t ents[32];
    uint32_t count = 0u;
    stfs_status_t rc;

    if (action == NULL) {
        fprintf(stderr, "用法: recycle list | sweep | purge\n");
        return 2;
    }
    if (strcmp(action, "list") == 0) {
        uint32_t i;

        memset(ents, 0, sizeof(ents));
        rc = stfs_meta_recycle_list(v->volume, ents, 32u, &count);
        printf("recycle list: rc=%d (%s) count=%u\n", (int)rc, rc_name(rc), (unsigned)count);
        for (i = 0u; i < count && i < 32u; i++) {
            printf("  name=[%s] subject={kind=%u a=%u b=%u} parent={kind=%u a=%u b=%u} file_id=%llu deleted_at_ns=%llu grace_remaining_ns=%lld is_dir=%u\n",
                   ents[i].name, (unsigned)ents[i].subject.kind,
                   (unsigned)ents[i].subject.a, (unsigned)ents[i].subject.b,
                   (unsigned)ents[i].parent.kind, (unsigned)ents[i].parent.a,
                   (unsigned)ents[i].parent.b, (unsigned long long)ents[i].file_id,
                   (unsigned long long)ents[i].deleted_at_ns,
                   (long long)ents[i].grace_remaining_ns, (unsigned)ents[i].is_dir);
        }
        return (rc == STFS_OK) ? 0 : 1;
    }
    if (strcmp(action, "sweep") == 0 || strcmp(action, "purge") == 0) {
        uint32_t force = (strcmp(action, "purge") == 0) ? 1u : 0u;

        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        rc = stfs_meta_recycle_sweep(v->volume, force, &res);
        printf("recycle %s: rc=%d (%s) considered=%u purged=%u expired=%u clusters_released=%llu\n",
               action, (int)rc, rc_name(rc), (unsigned)res.considered,
               (unsigned)res.purged, (unsigned)res.expired,
               (unsigned long long)res.clusters_released);
        return (rc == STFS_OK) ? 0 : 1;
    }
    fprintf(stderr, "recycle: 未知动作 %s（list|sweep|purge）\n", action);
    return 2;
}


/**
 * `maplba <cluster>`：打印某簇的**卷内相对 LBA / 介质绝对 LBA**（只读）。
 *
 * 为什么值得一个子命令：30 的簇空间是**按段铺**的（跳过了位图分片），
 * "LBA ↔ 簇"没有线性关系；B5 的 `--bad-lba` 是**绝对 LBA**，操作者需要能把
 * 出厂坏道区的 LBA 反查到簇区间（`--bad-lba` 启动时会打印反查结果，本命令用于事先确认）。
 */
static int cmd_maplba(use_vol_t *v, const char *arg)
{
    uint64_t c;
    uint64_t rel = 0u;
    stfs_status_t rc;
    uint32_t mounted_here = 0u;

    if (arg == NULL) {
        fprintf(stderr, "maplba: 需要簇号（maplba <cluster>）\n");
        return 2;
    }
    /*
     * 簇→LBA 的换算由 30 提供，而 30 的 cluster_count 只有**卷 open 之后**才成立
     * （vol_bind 只管装配）。故本命令在未挂载时先做一次**只读挂载**，映射完再关。
     */
    if (v->mctx.storage.cluster_count == 0u) {
        stfs_volume_info_t info;

        memset(&info, 0, sizeof(info));
        info.struct_size = (uint32_t)sizeof(info);
        rc = vol_mount(v, 1u, 1u, &info);
        if (rc != STFS_OK) {
            fprintf(stderr, "maplba: 只读挂载失败 rc=%d (%s)\n", (int)rc, rc_name(rc));
            return 1;
        }
        mounted_here = 1u;
    }
    c = (uint64_t)strtoull(arg, NULL, 10);
    rc = stfs_st_cluster_lba(&v->mctx.storage, (stfs_cluster_t)c, &rel);
    if (rc != STFS_OK) {
        fprintf(stderr, "maplba: 簇 %llu 越界或无映射（cluster_count=%llu）rc=%d (%s)\n",
                (unsigned long long)c,
                (unsigned long long)v->mctx.storage.cluster_count, (int)rc, rc_name(rc));
        return 1;
    }
    printf("maplba: cluster=%llu rel_lba=%llu abs_lba=%llu（cluster=%u = %llu 扇区，"
           "start_lba=%llu）\n",
           (unsigned long long)c, (unsigned long long)rel,
           (unsigned long long)(v->start_lba + rel),
           (unsigned)v->cluster_size,
           (unsigned long long)(v->cluster_size / USE_SECTOR),
           (unsigned long long)v->start_lba);
    if (mounted_here != 0u) {
        {
            stfs_status_t vrc2 = stfs_meta_volume_close(v->volume);
            if (vrc2 != STFS_OK) {
                fprintf(stderr, "volume close 失败 rc=%d ⇒ 本命令按失败处理\n", (int)vrc2);
                g_vol_close_fail = 1u;
            }
        }
        v->mounted = 0;
    }
    return 0;
}

/**
 * `badprobe`：**设备级守卫的直接负对照**（离线/真盘同一路径）。
 *
 * 对坏道区间做**一次读 + 一次写**，两次都必须被守卫在**下发设备之前**拒掉：
 * 读不得返回"看起来对"的内容，写不得真的落到盘上（因此本命令**零写**，
 * 在真盘上同样安全）；两次拒绝都必须计入 `bad_io_hits`（可观测）。
 */
static int cmd_badprobe(use_vol_t *v)
{
    uint8_t buf[USE_SECTOR];
    uint32_t done = 0u, timed_out = 0u;
    stfs_status_t rrc, wrc;
    uint64_t hits0;

    if (v->bad_count == 0u) {
        fprintf(stderr, "badprobe: 必须先声明 --bad-lba/--bad-count（本命令只测坏道区间）\n");
        return 2;
    }
    hits0 = v->bad_io_hits;
    memset(buf, 0xA5, sizeof(buf));
    rrc = v->mdev.read_sectors(&v->mdev, v->bad_lba, 1u, buf, 1000u, &done, &timed_out);
    done = 0u;
    timed_out = 0u;
    wrc = v->mdev.write_sectors(&v->mdev, v->bad_lba, 1u, buf, 1000u, &done, &timed_out);
    v->bad_io_expected = v->bad_io_hits;   /* 这两次是**有意**打的 */
    printf("badprobe: READ rc=%d (%s) / WRITE rc=%d (%s) / 守卫命中 +%llu\n",
           (int)rrc, rc_name(rrc), (int)wrc, rc_name(wrc),
           (unsigned long long)(v->bad_io_hits - hits0));
    if (rrc == STFS_OK || wrc == STFS_OK) {
        fprintf(stderr, "badprobe: **守卫没有拒**（读或写返回了 OK）⇒ 红\n");
        return 1;
    }
    if (v->bad_io_hits < hits0 + 2u) {
        fprintf(stderr, "badprobe: 拒绝次数不足（%llu）⇒ 守卫记账不完整 ⇒ 红\n",
                (unsigned long long)(v->bad_io_hits - hits0));
        return 1;
    }
    printf("badprobe: 读/写都在**设备调用之前**被守卫拒绝，且零字节写到介质 ✔\n");
    return 0;
}

/* ==========================================================================
 * B5 真机场景（--scenario realdisk：L1~L4）
 *
 * 为什么放在工具里、而不是写成一个"只会跑命令的脚本"：
 *   L1 要**原始设备**的尾延迟（脚本层看得见的只有命令耗时，混进了进程启动）；
 *   L2 要**故意把一段数据指到出厂坏道区**（只能由宿主分配面做，脚本做不出来）；
 *   L4 要"卸卷→重挂"的同一进程内连续性（跨进程会多一次打开/关闭的干扰）。
 * 四条都**不改任何库内判据**：L1 只记录；L2/L4 用既有公开面取证；L3 是既有命令的序列化。
 *
 * 级别：realdisk = 全跑；realdisk-l1 / -l2 / -l3 / -l4 = 单跑。
 * ========================================================================== */

/** 单调时钟（ns）：Windows = QPC；POSIX = CLOCK_MONOTONIC。仅 L1 的延迟测量用。 */
static uint64_t use_mono_ns(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;

    if (freq.QuadPart == 0) {
        (void)QueryPerformanceFrequency(&freq);
    }
    (void)QueryPerformanceCounter(&now);
    /* ticks → ns：QPC 计数（~93e9）乘 1e9 会溢出 int64 ⇒ 用 double（本处只要毫秒级基线） */
    if (freq.QuadPart <= 0) {
        return 0u;
    }
    return (uint64_t)(((double)now.QuadPart * 1.0e9) / (double)freq.QuadPart);
#else
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
#endif
}

static int use_u64_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;

    return (x < y) ? -1 : ((x > y) ? 1 : 0);
}

/** L1：对卷内 2000 个随机位置各读 4 KiB，记 p50/p99/max（**只记录，不改判据**）。 */
static int rd_latency(use_vol_t *v)
{
    const uint32_t samples = 2000u;
    const uint32_t want_sectors = 8u;                 /* 4 KiB */
    uint64_t *t = (uint64_t *)malloc(sizeof(uint64_t) * samples);
    uint8_t *buf = (uint8_t *)malloc((size_t)want_sectors * USE_SECTOR);
    uint32_t got = 0u, errs = 0u, tries = 0u;
    uint32_t rng = 0x9E3779B9u;
    uint64_t lo, hi;

    if (t == NULL || buf == NULL) {
        free(t);
        free(buf);
        fprintf(stderr, "L1: 内存不足（%u 个样本）\n", (unsigned)samples);
        return 1;
    }
    if (v->volume_sectors <= (uint64_t)want_sectors * 4u) {
        printf("L1: 卷太小（%llu 扇区）⇒ 跳过延迟基线\n",
               (unsigned long long)v->volume_sectors);
        free(t);
        free(buf);
        return 0;
    }
    lo = v->start_lba + (uint64_t)want_sectors;
    hi = v->start_lba + v->volume_sectors - (uint64_t)want_sectors;
    printf("L1: 延迟基线 —— %u 个随机 4 KiB 读（区间 [%llu, %llu)，timeout=2000 ms）\n",
           (unsigned)samples, (unsigned long long)lo, (unsigned long long)hi);
    while (got < samples && tries < samples * 8u) {
        uint64_t span = hi - lo;
        uint64_t lba;
        uint64_t t0, t1;
        uint32_t done = 0u, timed_out = 0u;
        stfs_status_t rc;

        tries++;
        rng = rng * 1664525u + 1013904223u;
        lba = lo + ((uint64_t)rng % (span != 0u ? span : 1u));
        if (use_bad_io_overlap(v, lba, want_sectors) != 0) {
            continue;                                  /* 不测坏道区（那是 L2 的面） */
        }
        t0 = use_mono_ns();
        rc = v->mdev.read_sectors(&v->mdev, lba, want_sectors, buf, 2000u, &done, &timed_out);
        t1 = use_mono_ns();
        if (rc != STFS_OK || done != want_sectors) {
            errs++;
            continue;                                  /* 错误不计入延迟分布（单列计数） */
        }
        t[got++] = (t1 > t0) ? (t1 - t0) : 0u;
    }
    if (got == 0u) {
        printf("L1: **一次成功读都没有**（errors=%u）⇒ 介质不可用，如实红\n", (unsigned)errs);
        free(t);
        free(buf);
        return 1;
    }
    qsort(t, got, sizeof(uint64_t), use_u64_cmp);
    {
        uint64_t p50 = t[(got * 50u) / 100u];
        uint64_t p99 = t[(got * 99u) / 100u];
        uint64_t mx = t[got - 1u];

        printf("L1: 样本=%u errors=%u p50=%llu us p99=%llu us max=%llu us\n",
               (unsigned)got, (unsigned)errs,
               (unsigned long long)(p50 / 1000u), (unsigned long long)(p99 / 1000u),
               (unsigned long long)(mx / 1000u));
        printf("L1: %s\n",
               (p99 / 1000u > 100u)
                   ? "**p99 > 100 ms** ⇒ 库侧 100 ms 硬超时（STFS_SAFEPATH_IO_TIMEOUT_MS）"
                     "对这块老盘不适用：这是**真实结论**，处置是抬超时或分段重试（不改判据）"
                   : "p99 <= 100 ms ⇒ 库侧 100 ms 硬超时对本盘**够用**（本结果如实记录）");
    }
    free(t);
    free(buf);
    return 0;
}

/**
 * L2：坏道负对照 —— 把一段数据**强制**指到出厂坏道区首簇：
 *   ① 写必须**如实报错**（绝不"成功"）；
 *   ② 回读必须**如实报错**（绝不返回"看起来对"的内容）；
 *   ③ 该簇必须被标坏/隔离（30 的坏道位图，可查询时才算数；查不到就如实 SKIP）；
 *   ④ 之后的分配**不得**再落进该区间（可用簇集已减去它）。
 */
/* markbad <abs_lba> <count>: report bad sectors (MARK_ONLY) into the 30 bad-sector bitmap,
 * flush, and verify every touched cluster via stfs_st_cluster_is_bad. */
static int cmd_markbad(use_vol_t *v, const char *a_lba, const char *a_count)
{
    uint64_t abs_lba, count, rel, t;
    uint32_t cs;
    uint64_t lo, hi, c;
    stfs_st_report_result_t rep;
    stfs_st_flush_result_t fl;
    stfs_status_t rc;
    int fails = 0;

    if (v == NULL || a_lba == NULL || a_count == NULL) {
        fprintf(stderr, "markbad: usage: markbad <abs_lba> <sector_count>\n");
        return 2;
    }
    abs_lba = (uint64_t)strtoull(a_lba, NULL, 10);
    count = (uint64_t)strtoull(a_count, NULL, 10);
    cs = v->cluster_size;
    if (count == 0u || cs == 0u) { return 2; }
    if (abs_lba < v->start_lba) {
        fprintf(stderr, "markbad: abs_lba=%llu < start_lba=%llu\n",
                (unsigned long long)abs_lba, (unsigned long long)v->start_lba);
        return 2;
    }
    rel = abs_lba - v->start_lba;
    if (rel + count > v->volume_sectors) {
        fprintf(stderr, "markbad: range %llu..%llu outside volume\n",
                (unsigned long long)rel, (unsigned long long)(rel + count));
        return 2;
    }
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_st_bad_sector_report(v->mctx.storage_handle, rel, (uint32_t)count,
                                   (uint32_t)STFS_BADSECTOR_MARK_ONLY, &rep);
    printf("markbad: abs_lba=%llu rel_lba=%llu count=%llu -> rc=%d (%s) marked=%u already=%u shards_changed=%u action_status=%d\n",
           (unsigned long long)abs_lba, (unsigned long long)rel, (unsigned long long)count,
           (int)rc, rc_name(rc), (unsigned)rep.marked, (unsigned)rep.already_marked,
           (unsigned)rep.shards_changed, (int)rep.action_status);
    if (rc != STFS_OK) { return 1; }
    memset(&fl, 0, sizeof(fl));
    fl.struct_size = (uint32_t)sizeof(fl);
    rc = stfs_st_flush(v->mctx.storage_handle, 1u, &fl);
    printf("markbad: flush rc=%d (%s) shards_written=%u device_barrier=%u bytes_flushed=%llu\n",
           (int)rc, rc_name(rc), (unsigned)fl.shards_written, (unsigned)fl.device_barrier,
           (unsigned long long)fl.bytes_flushed);
    if (rc != STFS_OK) { fails++; }
    /* find first cluster covering rel directly from the 30 segmented geometry */
    lo = 0u; hi = 0u;
    {
        uint32_t si;
        for (si = 0u; si < v->mctx.storage.segment_count; si++) {
            uint64_t seg_start = v->mctx.storage.geometry.segments[si].start_lba;
            uint64_t seg_secs = v->mctx.storage.segment_cluster_count[si] * v->mctx.storage.cluster_sectors;
            if (rel >= seg_start && rel < seg_start + seg_secs) {
                lo = v->mctx.storage.segment_cluster_base[si] +
                     (rel - seg_start) / v->mctx.storage.cluster_sectors;
                hi = 1u;
                break;
            }
        }
    }
    if (hi == 0u) {
        fprintf(stderr, "markbad: rel_lba=%llu not in any 30 data segment\n", (unsigned long long)rel);
        return 1;
    }
    c = lo;
    t = rel + count;
    for (; c < v->mctx.storage.cluster_count; c++) {
        uint64_t lba = 0u;
        uint32_t bad = 0u;
        if (stfs_st_cluster_lba(&v->mctx.storage, (stfs_cluster_t)c, &lba) != STFS_OK) { break; }
        if (lba >= t) { break; }
        rc = stfs_st_cluster_is_bad(v->mctx.storage_handle, (stfs_cluster_t)c, &bad);
        printf("markbad: cluster=%llu lba=%llu is_bad rc=%d (%s) bad=%u\n",
               (unsigned long long)c, (unsigned long long)lba, (int)rc, rc_name(rc), (unsigned)bad);
        if (rc != STFS_OK || bad == 0u) { fails++; }
    }
    return (fails != 0) ? 1 : 0;
}

/* badbits [cluster...]: read the whole 30 bad-cluster bitset and print summary + queried bits. */
static int cmd_badbits(use_vol_t *v, const char *a1, const char *a2, const char *a3)
{
    uint64_t n = v->mctx.storage.cluster_count;
    uint64_t bytes = (n + 7u) / 8u;
    uint8_t *bits = NULL;
    uint8_t *scratch = NULL;
    stfs_st_bad_cluster_bitset_result_t out;
    stfs_status_t rc;
    const char *args[3];
    int i, fails = 0;

    bits = (uint8_t *)calloc(1u, (size_t)bytes);
    scratch = (uint8_t *)malloc(65536u);
    if (bits == NULL || scratch == NULL) { free(bits); free(scratch); return 2; }
    memset(&out, 0, sizeof(out));
    out.struct_size = (uint32_t)sizeof(out);
    rc = stfs_st_bad_cluster_bitset(v->mctx.storage_handle, bits, bytes, scratch, 65536u, &out);
    printf("badbits: rc=%d (%s) ShardsTotal=%u Ok=%u Bad=%u Empty=%u Stale=%u Garbage=%u Rescan=%u BadClusters=%u Bytes=%llu\n",
           (int)rc, rc_name(rc), (unsigned)out.shards_total, (unsigned)out.shards_ok,
           (unsigned)out.shards_bad, (unsigned)out.shards_empty, (unsigned)out.shards_stale,
           (unsigned)out.shards_garbage, (unsigned)out.needs_rescan, (unsigned)out.bad_clusters,
           (unsigned long long)bytes);
    if (rc != STFS_OK) { free(bits); free(scratch); return 1; }
    if (out.bad_clusters != 0u) {
        uint64_t ci;
        int printed = 0;
        for (ci = 0u; ci < n && printed < 32; ci++) {
            if (((bits[ci >> 3] >> (ci & 7u)) & 1u) != 0u) {
                uint64_t lba = 0u;
                (void)stfs_st_cluster_lba(&v->mctx.storage, (stfs_cluster_t)ci, &lba);
                printf("badbits: bad_cluster=%llu lba=%llu\n", (unsigned long long)ci, (unsigned long long)lba);
                printed++;
            }
        }
    }
    args[0] = a1; args[1] = a2; args[2] = a3;
    for (i = 0; i < 3; i++) {
        uint64_t c;
        if (args[i] == NULL) { continue; }
        c = (uint64_t)strtoull(args[i], NULL, 10);
        if (c >= n) {
            printf("badbits: cluster=%llu out of range (n=%llu)\n",
                   (unsigned long long)c, (unsigned long long)n);
            fails++;
        } else {
            unsigned b = (unsigned)((bits[c >> 3] >> (c & 7u)) & 1u);
            printf("badbits: cluster=%llu bad=%u\n", (unsigned long long)c, b);
        }
    }
    free(bits); free(scratch);
    return (fails != 0) ? 1 : 0;
}

static int rd_bad_negative(use_vol_t *v)
{
    uint32_t cs;
    uint8_t *buf;
    stfs_st_io_result_t io;
    stfs_status_t rc;
    stfs_cluster_t c;
    uint64_t hits0;
    int fails = 0;
    uint32_t k;

    if (v->bad_count == 0u) {
        printf("L2: 未给 --bad-lba/--bad-count ⇒ **跳过**（如实说明，不当通过）\n");
        return 0;
    }
    cs = v->cluster_size;
    buf = (uint8_t *)malloc(cs);
    if (buf == NULL) {
        fprintf(stderr, "L2: 内存不足（%u B）\n", (unsigned)cs);
        return 1;
    }
    c = (stfs_cluster_t)v->bad_c0;
    hits0 = v->bad_io_hits;
    printf("L2: 坏道负对照 —— 强制写卷内簇 %llu（= LBA %llu 起，坏道区间首簇）\n",
           (unsigned long long)c, (unsigned long long)v->bad_lba);

    memset(buf, 0x5Au, (size_t)cs);
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_st_cluster_write(v->mctx.storage_handle, c, buf, cs,
                               (uint32_t)STFS_ST_PURPOSE_NORMAL, &io);
    printf("L2-①: 写坏道簇 rc=%d (%s)（bytes_done=%u）—— %s\n", (int)rc, rc_name(rc),
           (unsigned)io.bytes_done,
           (rc != STFS_OK) ? "如实报错 ✔" : "**竟返回成功 —— 实现缺陷**");
    if (rc == STFS_OK) {
        fails++;
    }
    memset(buf, 0, (size_t)cs);
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_st_cluster_read(v->mctx.storage_handle, c, buf, cs,
                              (uint32_t)STFS_VERIFY_NONE, &io);
    printf("L2-②: 回读坏道簇 rc=%d (%s) —— %s\n", (int)rc, rc_name(rc),
           (rc != STFS_OK) ? "如实报错 ✔（未返回看起来对的内容）"
                           : "**竟返回成功 —— 可能把坏道当好数据**");
    if (rc == STFS_OK) {
        fails++;
    }
    {
        uint64_t rel = 0u;
        stfs_st_report_result_t rep;
        uint32_t bad = 0u;

        /*
         * 设备已经如实报错 ⇒ 宿主必须把**学到的事实**登记进位图（30 的公开面
         * stfs_st_bad_sector_report，action = MARK_ONLY：只登记、不发起修复写）。
         * 这一步不是"帮实现兜底"，而是 B5 计划要求的"坏道块必须被标坏/隔离"的
         * **唯一公开通道**：工具是"知道这段是出厂坏道"的那一方。
         */
        rc = stfs_st_cluster_lba(&v->mctx.storage, c, &rel);
        if (rc != STFS_OK) {
            printf("L2-③: 簇→LBA 换算失败 rc=%d (%s) ⇒ 红\n", (int)rc, rc_name(rc));
            fails++;
        } else {
            memset(&rep, 0, sizeof(rep));
            rep.struct_size = (uint32_t)sizeof(rep);
            rc = stfs_st_bad_sector_report(v->mctx.storage_handle, rel,
                                           (uint32_t)(cs / USE_SECTOR),
                                           (uint32_t)STFS_BADSECTOR_MARK_ONLY, &rep);
            printf("L2-③: 上报坏道（rel_lba=%llu count=%u）rc=%d (%s) marked=%u already=%u\n",
                   (unsigned long long)rel, (unsigned)(cs / USE_SECTOR), (int)rc, rc_name(rc),
                   (unsigned)rep.marked, (unsigned)rep.already_marked);
            if (rc != STFS_OK) {
                fails++;
            }
        }
        rc = stfs_st_cluster_is_bad(v->mctx.storage_handle, c, &bad);
        if (rc == STFS_ERR_NOT_SUPPORTED) {
            printf("L2-③: 本卷坏道位图不可用 ⇒ 隔离面 **SKIP**（如实，不当通过）\n");
        } else if (rc != STFS_OK) {
            printf("L2-③: 查询坏道标记 rc=%d (%s) ⇒ **红**\n", (int)rc, rc_name(rc));
            fails++;
        } else if (bad == 0u) {
            printf("L2-③: 坏道簇**未被标坏/隔离** ⇒ 红（后续分配可能再次落进去）\n");
            fails++;
        } else {
            printf("L2-③: 坏道簇已被标坏/隔离 ✔\n");
        }
    }
    for (k = 0u; k < 5u; k++) {
        uint64_t first = 0u;

        rc = use_alloc_clusters((void *)v, 4u, (uint32_t)STFS_ST_PURPOSE_NORMAL, &first);
        if (rc != STFS_OK) {
            printf("L2-④: 第 %u 次后续分配 rc=%d (%s)（无可用空间 ⇒ 也算不落进去）\n",
                   (unsigned)(k + 1u), (int)rc, rc_name(rc));
            break;
        }
        if (first < v->bad_c1 && first + 4u > v->bad_c0) {
            printf("L2-④: 第 %u 次分配 **落进坏道区间** [%llu, %llu) ⇒ 红\n",
                   (unsigned)(k + 1u), (unsigned long long)first,
                   (unsigned long long)(first + 4u));
            fails++;
        }
        (void)use_free_clusters((void *)v, (stfs_cluster_t)first, 4u);
    }
    printf("L2-④: 后续分配 5 次，均未落进坏道区间 %s\n", (fails == 0) ? "✔" : "（见上）");
    /*
     * L2 期间的读写命中是**有意**的（负对照本体）⇒ 把它们记进"允许值"，
     * 之后（L3/L4/收尾）再有任何命中都算实现缺陷。
     */
    v->bad_io_expected = v->bad_io_hits;
    printf("L2: 本次负对照设备命中 %llu 次（记为**有意**；此后命中即缺陷）\n",
           (unsigned long long)(v->bad_io_hits - hits0));
    free(buf);
    return (fails == 0) ? 0 : 1;
}

/** L3：整卷功能序列（格式化已由 d0_mkfs 完成；本步是既有命令的真卷序列化 + 复读）。 */
static int rd_ladder(use_vol_t *v)
{
    int fails = 0;
    const uint64_t three_mib = UINT64_C(3) * 1024u * 1024u;
    const uint64_t one_mib = UINT64_C(1) * 1024u * 1024u;

    printf("L3: 整卷功能序列开始（mkdir / 写 3 MiB / 读回比对 / truncate / stat / extents / ls / rm）\n");
    fails += (cmd_mkdir(v, "/rd") != 0) ? 1 : 0;
    fails += (cmd_putpat(v, "/rd/a.bin", three_mib, 7u) != 0) ? 1 : 0;
    fails += (cmd_get(v, "/rd/a.bin", 1, 7u, NULL) != 0) ? 1 : 0;
    fails += (cmd_truncate(v, "/rd/a.bin", one_mib + (UINT64_C(1) << 19)) != 0) ? 1 : 0;
    fails += (cmd_get(v, "/rd/a.bin", 1, 7u, NULL) != 0) ? 1 : 0;
    fails += (cmd_stat(v, "/rd/a.bin") != 0) ? 1 : 0;
    /* 注：extents 是**自挂载的只读命令**（内部再 mount 一次）；本场景此刻已 rw 挂载，
     * 二次挂载会被 40 如实拒成 TXN_CONFLICT。故 extents 由独立命令覆盖（tools/use_e2e.py
     * 的对应项 + 操作者直接跑），**不在 L3 里假装跑过**。 */
    fails += (cmd_ls(v, "/rd") != 0) ? 1 : 0;
    fails += (cmd_putpat(v, "/rd/b.bin", one_mib, 9u) != 0) ? 1 : 0;
    fails += (cmd_ls(v, "/rd") != 0) ? 1 : 0;
    fails += (cmd_rm(v, "/rd/b.bin", 0u) != 0) ? 1 : 0;
    printf("L3: 整卷功能序列 %s（失败步数 %d）\n", (fails == 0) ? "通过" : "**有失败步**", fails);
    return (fails == 0) ? 0 : 1;
}

/** L4：写入后**不主动 flush** → 卸卷 → 重新挂载（分配器按盘上真相重建）→ 逐字节复读。 */
static int rd_remount_consistency(use_vol_t *v)
{
    stfs_volume_info_t info;
    stfs_status_t rc;
    int fails = 0;
    const uint64_t one_mib = UINT64_C(1) * 1024u * 1024u;

    printf("L4: 掉电式一致性 —— 写 1 MiB → **不主动 flush** → 卸卷 → 重挂 → 逐字节复读\n");
    (void)cmd_mkdir(v, "/rd");       /* 单跑 -l4 时目录可能还不存在（已存在 ⇒ NAME_CONFLICT，忽略） */
    if (cmd_putpat(v, "/rd/persist.bin", one_mib, 21u) != 0) {
        printf("L4: 写入失败 ⇒ 红\n");
        return 1;
    }
    if (v->mounted) {
        rc = stfs_meta_volume_close(v->volume);
        v->mounted = 0;
        if (rc != STFS_OK) {
            printf("L4: 卸卷 rc=%d (%s) ⇒ 红\n", (int)rc, rc_name(rc));
            return 1;
        }
    }
    v->mctx.storage.flags &= ~(uint32_t)STFS_ST_OPEN_READ_ONLY;
    memset(&info, 0, sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    rc = vol_mount_rw_safe(v, &info);
    if (rc != STFS_OK) {
        printf("L4: 重挂 rc=%d (%s) ⇒ **journal/账本在未刷缓存下不自洽** ⇒ 红\n",
               (int)rc, rc_name(rc));
        return 1;
    }
    if (cmd_get(v, "/rd/persist.bin", 1, 21u, NULL) != 0) {
        printf("L4: 重挂后逐字节复读**不一致** ⇒ 红\n");
        fails++;
    } else {
        printf("L4: 重挂后逐字节复读一致 ✔\n");
    }
    return (fails == 0) ? 0 : 1;
}

/** `--scenario realdisk[-l1|-l2|-l3|-l4]` 的总编排。 */
static int cmd_realdisk(use_vol_t *v)
{
    uint32_t level = 0u;          /* 0 = 全跑 */
    stfs_volume_info_t info;
    stfs_status_t rc;
    int fails = 0;

    if (v->scenario == NULL) {
        return 2;
    }
    if (strcmp(v->scenario, "realdisk-l1") == 0) {
        level = 1u;
    } else if (strcmp(v->scenario, "realdisk-l2") == 0) {
        level = 2u;
    } else if (strcmp(v->scenario, "realdisk-l3") == 0) {
        level = 3u;
    } else if (strcmp(v->scenario, "realdisk-l4") == 0) {
        level = 4u;
    } else if (strcmp(v->scenario, "realdisk") != 0) {
        fprintf(stderr, "--scenario 只认 realdisk | realdisk-l1 | -l2 | -l3 | -l4（收到 \"%s\"）\n",
                v->scenario);
        return 2;
    }
    if (v->kind != CARRIER_PHYS) {
        fprintf(stderr, "--scenario realdisk 只能配 --disk N（真盘路径）；"
                        "离线演练请用 --disk 0 --selftest-identity ... --image <镜像>\n");
        return 2;
    }
    printf("scenario: realdisk%s（坏道区间 %s；双确认 env=%u flag=%u）\n",
           (level == 0u) ? "" : (level == 1u) ? "-l1" : (level == 2u) ? "-l2"
                                                         : (level == 3u) ? "-l3" : "-l4",
           (v->bad_count != 0u) ? "已声明" : "未声明",
           (unsigned)stfs_phys_env_destructive_ok(), (unsigned)v->erase_ack);

    if (level == 0u || level == 1u) {
        fails += rd_latency(v);
    }
    if (level == 0u || level >= 2u) {
        rc = vol_mount_rw_safe(v, &info);
        if (rc != STFS_OK) {
            fprintf(stderr, "scenario: 读写挂载失败 rc=%d (%s) ⇒ 红\n", (int)rc, rc_name(rc));
            return 1;
        }
        if (level == 0u || level == 2u) {
            fails += rd_bad_negative(v);
        }
        if (level == 0u || level == 3u) {
            fails += rd_ladder(v);
        }
        if (level == 0u || level == 4u) {
            fails += rd_remount_consistency(v);
        }
    }
    if (v->bad_count != 0u) {
        printf("scenario: 坏道守卫总账 —— 命中 %llu 次（有意 %llu 次）%s\n",
               (unsigned long long)v->bad_io_hits, (unsigned long long)v->bad_io_expected,
               (v->bad_io_hits > v->bad_io_expected) ? " ⇒ **实现缺陷：有读写落进坏道区间**"
                                                     : " ✔");
        if (v->bad_io_hits > v->bad_io_expected) {
            fails++;
        }
    }
    printf("scenario: realdisk %s（失败项 %d）\n", (fails == 0) ? "**通过**" : "**红**", fails);
    return (fails == 0) ? 0 : 1;
}

/* ---------------------------------------------------------------- main */

/**
 * ★#24-B1：严格的十进制 u64 解析 —— 参数层"给没给"与"值合不合法"必须分得开。
 * 旧版一律 `strtoull(argv[++i], NULL, 10)`：错字（"abc"）与脚本空变量都静默变成 0，
 * 而 0 又被当"未给"的哨兵 ⇒ 打错参数等于把分区长度交给"整个介质"。
 * 返回 1 = 整串都是十进制数字且不溢出；0 = 不是（含正负号 / 空白 / 0x 前缀都不认）。
 */
static int use_arg_u64(const char *s, uint64_t *out)
{
    uint64_t   acc = 0ull;
    const char *p = s;

    if (s == NULL || s[0] == '\0') {
        return 0;
    }
    for (; *p != '\0'; p++) {
        uint64_t d;

        if (*p < '0' || *p > '9') {
            return 0;
        }
        d = (uint64_t)(*p - '0');
        if (acc > (UINT64_MAX - d) / 10ull) {
            return 0;
        }
        acc = acc * 10ull + d;
    }
    *out = acc;
    return 1;
}

/* ------------------------ 子命令表：命令名的**唯一来源** ------------------------ */
/*
 * 2026-12-14：命令名原来在 main 里写了 4 份（写命令白名单 / 只读命令白名单 / 只读分派链 /
 * 写分派链），usage() 里还有第 5 份。四份手工维护的名字表必然漂移，实测已经漂了三处：
 *
 *   · `batch` 在分派链里有（RW 块第一支），两份白名单里都没有 ⇒ 它既不算只读也不算写：
 *     走 RW 挂载（水印 + 分配器重建，真写盘），但 `g_cur_write_cmd=0` ⇒ close 失败只
 *     告警不判红 —— 一批写操作失败了却可能以 0 退出；
 *   · `footprint` 两条白名单都不在（它在挂载之前就分派了），名字表里根本查不到它；
 *   · `mountonly` 在只读白名单里有，usage() 里没有 ⇒ 帮助里查不到这条命令。
 *
 * 漂移的代价不是"帮助文本不齐"，而是**打错一个命令名会先做读写挂载**：命令名在挂载
 * 之前从来没有被校验过（分类靠 strcmp 链赋值，不匹配就双双留 0 ⇒ 落到写块 ⇒ 水印 +
 * 分配器重建 + RW 挂载），最后才在分派链末尾报"未知子命令"。实测（128 MiB 卷镜像，
 * 命令名写成 `boguscmd`）：退出码 2，但镜像 SHA-256 变了 —— 分配器重建把状态落了盘。
 *
 * 所以：名字 / 读写属性 / 帮助文本三样都只在这张表里写一次。分类由 use_cmd_find()
 * 查表得出；未知名字在**打开介质之前**就拒（main 里紧跟 op 解析之后）。分派链仍然按
 * 名字走（那是"动作"，不是"分类"），但它们现在只可能因为"参数不足"落到 else。
 */
#define USE_CMD_RO 0x1u   /* 只读：只读挂载，且不要求破坏性双确认（身份闸照旧） */
#define USE_CMD_RW 0x2u   /* 写：读写挂载，且 close 失败必须翻红 */

/* usage() 右列起始列（1 基）。表里 desc 短的行按它对齐；desc 以 '\n' 开头的是
 * 多行描述，自带续行缩进，不走对齐。 */
#define USE_CMD_DESC_COL 38u

typedef struct {
    const char *name;   /* 命令名（argv 里那个词）；**NULL = 纯展示行**（不是命令） */
    uint32_t    flags;  /* USE_CMD_RO / USE_CMD_RW（0 = 既不读也不写，如 footprint） */
    const char *args;   /* usage 左列：名字**后面**那截（含原有的对齐空格） */
    const char *desc;   /* usage 右列；NULL = 不列进 usage（另在别处讲）；'\n' 开头 = 多行 */
} use_cmd_t;

static int cmd_pack_batch(use_vol_t *v)
{
    uint32_t n = 0u;
    uint32_t pbs = 0u;
    stfs_status_t rc;
    if (v == NULL || v->pack_scratch == NULL || g_pack_on == 0 || g_pack_batch == 0) {
        fprintf(stderr, "pack_batch: 需要 --pack on --pack-batch\n");
        return 2;
    }
    pbs = (uint32_t)STFS_META_PACK_SPACE_BYTES((uint64_t)v->cluster_size - 8u);
    v->mctx.pack_scratch = v->pack_scratch;
    v->mctx.pack_scratch_bytes = pbs;
    rc = stfs_meta_pack_absorb_batch(v->volume, v->pack_scratch, pbs, 0u, &n);
    v->mctx.pack_scratch = NULL;
    printf("pack_batch: rc=%d members=%u io_writes=%llu\n", (int)rc, (unsigned)n,
           (unsigned long long)v->mctx.storage.io_write_calls);
    return (rc == STFS_OK) ? 0 : 1;
}

static const use_cmd_t use_cmds[] = {
    { "probe",          USE_CMD_RO, "",
      "只读核身（物理盘零写核身 / 卷只读挂载）" },
    { "ledger",         USE_CMD_RO, "",
      "只读总账核验 + 卷信息" },
    { "volinfo",        USE_CMD_RW, " rw",
      "可写挂载后打印 vol_attrs 两个脏位（会写盘；理由见命令实现处）" },
    { "identify",       USE_CMD_RO, "",
      "库的轻量卷身份（is_stfs / uuid / 各层版本；不建上下文、不写）" },
    { "mkdir",          USE_CMD_RW, "  <path>", "" },
    { "create",         USE_CMD_RW, " <path>", "" },
    { "put",            USE_CMD_RW, "    <path> <hostfile>", "" },
    { "pack_batch",     USE_CMD_RW, "", "D2-b：显式调用 stfs_meta_pack_absorb_batch（需 --pack on --pack-batch）" },
    { "putpat",         USE_CMD_RW, " <path> <bytes> [--seed S]", "" },
    { "get",            USE_CMD_RO, "    <path> [--seed S] [--out <file>]", "" },
    { "putfile",        USE_CMD_RW, " <path> <hostfile> [--offset O] [--len N] [--src-offset S]",
      "流式写入（S=从源第 S 字节起取 ⇒ 续写可表达）" },
    { "getfile",        USE_CMD_RO, " <path> <hostfile> [--offset O] [--len N]",
      "流式读回（内存有界，任意大小）" },
    { "batch",          USE_CMD_RW, " <script>",
      "按脚本逐行执行（mkdir/create/rm/stat/getfile/putfile）；写命令，close 失败判红" },
    { "extents",        USE_CMD_RO, " <path>",
      "只读：物理连续段数 runs / 链长 block_count" },
    { "truncate",       USE_CMD_RW, " <path> <bytes>",
      "截断（缩/扩同一路径；扩的部分补 0）" },
    { "ls",             USE_CMD_RO, "     [path]", "" },
    { "stat",           USE_CMD_RO, "   <path>", "" },
    { "rm",             USE_CMD_RW, "     <path> [--recursive]", "" },
    { "undelete",       USE_CMD_RW, " <path>",
      "B4-②：从回收站恢复（宽限外/已清空 ⇒ NOT_FOUND）" },
    { "recycle",        USE_CMD_RW, " list | sweep | purge",
      "B4-②：回收站清点 / 到期回收 / 手动清空" },
    /* 纯展示行：全局开关，不是子命令（放在原位置，避免帮助里"漂移"） */
    { NULL, 0u, "  --recycle on|off                   B4-②：回收站语义（默认 on）", NULL },
    { NULL, 0u, "  --recycle-grace <seconds>          宽限秒数（默认 2592000 = 30 天；**0 = 立即回收**）", NULL },
    { NULL, 0u, "  --sparse                           稀疏写（put/putpat/putfile）：全零块不分配簇、记洞段", NULL },
    { NULL, 0u, "  --refcount                         挂载后启用引用计数（40 attach；4096 条缓冲）——COW 克隆的前置", NULL },
    { "snapshot",       USE_CMD_RW, " list | create <name> | info <id> | destroy <id>",
      "\n                                     | clone <snap-id> <subvol-name> [--clone-full]"
      "\n                                     | subvols"
      "\n                                     B4-①：快照/子卷入口" },
    /* 纯展示行：挂视图的全局开关（只读），不是子命令 */
    { NULL, 0u, "  --snapshot <id> / --subvol <id>     B4-①：**挂视图**（只读）——配合 get/ls/stat；", NULL },
    { NULL, 0u, "                                     如 get /a.txt --snapshot 1 读回快照时刻的文件；", NULL },
    { NULL, 0u, "                                     对视图写必然 READ_ONLY（负对照）", NULL },
    { "recover",        USE_CMD_RO, "",
      "**只读**（零写）：50 恢复探测（总账来源）+ 树自洽 + 重放计时" },
    { "rescue",         USE_CMD_RO, " [--regions N] [--repair] [--payload]",
      "\n                                     **只读**（零写）：50 抢救勘察入口（B10 ③）——"
      "\n                                     区域表取自几何（包 30 划分），逐区域勘察；坏点跳过＋"
      "\n                                     逐条点名、扫描继续；元数据面必做先做；"
      "\n                                     kept + lost == covered 与归属守恒在工具侧再核一遍。"
      "\n                                     --repair = 写意图 / --payload = 载荷面：两者都**如实**"
      "\n                                     非 0 退出（READ_ONLY / NOT_SUPPORTED），不给假绿" },
    { "footprint",      0u,         " [--reset] [--file <id>]",
      "**不碰介质**：70 脚印内存面遥测（在册条数 / 累计登记"
      "\n                                     次数 / 逐条 / 按身份查最新）；--reset = 读一次并结清" },
    { "checkpoint",     USE_CMD_RW, " [--interrupt-at N]",
      "50 检查点：自上而下逐格推进 + 树自洽；"
      "\n                                     根日志区未建则首建；N = 注入中断点（负对照）" },
    { "reclaim",        USE_CMD_RW, " [path]",
      "回收：簇状态清点 + 孤儿簇回收（hold/unhold 授权通道）"
      "\n                                     + 水印前后对比；给了 path 先删它 ⇒ 回收有真凭据" },
    { "alloc",          USE_CMD_RW, "  [info|states|check] [--offset F] [--len N]",
      "\n                                     包 70 有状态分配器操作面：info=账目/诊断，"
      "\n                                     states=区间状态，check=保留窗口三态自检（带牙）" },
    { "defrag",         USE_CMD_RW, " <path> [--no-probe]",
      "块级整理：真实重布局 + **70-G 实测判据**"
      "\n                                     （探针真查 40 公开面主体表行 obj_cluster）"
      "\n                                     + 终态观测；--no-probe = 负对照（应 NOT_WIRED）" },
    { "defrag-journal", USE_CMD_RW, " [--no-probe|--lie-offset|--stop-after-offset]",
      "\n                                     日志区搬家 A→B：50 公开面真读真验（AC-70.11 的生产接线）"
      "\n                                     实测成立才落\"先偏移、后释放\"；三种负对照均非 0 退出" },
    { "compact",        USE_CMD_RW, " <path>",
      "文件级整理：整链重布局 ⇒ 段数前后对比 + CRC 复验" },
    { "media-bulk",     USE_CMD_RW, " <mib> --at-lba <L>",
      "介质级多 MiB 写回比对（**仅镜像**）" },
    { "maplba",         USE_CMD_RO, "", NULL },        /* 帮助在「B5 真机」段 */
    { "badbits",        USE_CMD_RO, " [cluster...]",
      "只读：读 30 坏簇位图分片，打印 Shards/Empty/Stale/Garbage/BadClusters 并查给定簇位" },
    { "markbad",        USE_CMD_RW, " <abs_lba> <sector_count>",
      "写：用 30 stfs_st_bad_sector_report(MARK_ONLY) 把绝对 LBA 区间的坏扇区写入坏道位图，flush 后用 cluster_is_bad 逐簇复核" },
    { "badprobe",       USE_CMD_RO, "", NULL },        /* 帮助在「B5 真机」段 */
    { "mountonly",      USE_CMD_RO, "",
      "★只挂载、不碰目录/文件（纯挂载成本基线；走只读挂载，RW 挂载本身会写盘）" },
    /* --scenario 自带动作（L1~L4）且自己管挂载/卸挂 ⇒ 按写命令处理；帮助在「B5 真机」段。 */
    { "scenario",       USE_CMD_RW, "", NULL },
};

#define USE_CMD_COUNT (sizeof(use_cmds) / sizeof(use_cmds[0]))

static const use_cmd_t *use_cmd_find(const char *name)
{
    size_t i;

    if (name == NULL) {
        return NULL;
    }
    for (i = 0u; i < USE_CMD_COUNT; i++) {
        if (use_cmds[i].name == NULL) {
            continue;               /* 纯展示行不是命令 */
        }
        if (strcmp(use_cmds[i].name, name) == 0) {
            return &use_cmds[i];
        }
    }
    return NULL;
}

static void usage(void)
{
    printf(
        "stfs_use — StFS 设备承载模式（介质 + 起始 LBA 上的**文件级**操作）\n"
        "\n"
        "介质（二选一，必须显式声明）：\n"
        "  --image <path>                     常规文件作为介质（等价介质，供演练）\n"
        "  --disk <N> --expect-serial <SN>    物理盘（走 tools/stfs_physdisk 的全部护栏）\n"
        "  --allow-stfs-partition             **opt-in**：判据⑥ 放宽为\"盘上只有合法 StFS MBR\n"
        "                                     分区\"（默认关；格式化后的盘**必须**给这一项，\n"
        "                                     否则文件级操作会被护栏自锁）。混合盘/非 StFS 类型仍拒。\n"
        "  --start-lba <L>                    卷在介质内的起始 LBA（512 B 单位；真盘=2048）。\n"
        "                                     0 是**合法值**（卷在介质起点）——给 0 不再触发\n"
        "                                     「未给 --start-lba」警告；只有真的不给才提示。\n"
        "  --count-sectors <N|auto>           分区扇区数（真盘=1953523120）。**必须给**：\n"
        "                                     否则簇空间会伸到分区之外（真盘上即写别的分区）。\n"
        "                                     0 不是合法长度 ⇒ 明确报错（**不会**退化成整个介质）；\n"
        "                                     要「用卷视图容量」请显式写字面量 auto。\n"
        "  --cluster <K>                      簇大小（默认 %u）\n"
        "  --rows <N>                         调用方给的**主体表行内存**（行数；默认 = 暂存区主体槽，\n"
        "                                     4 KiB 簇 ≈ 4193 行）。上限只由它与盘空间决定。\n"
        "  --pack on|off                      B2：pack 面（关闭时收纳 + 死包整包归还）。默认 off =\n"
        "  --pack-batch                       与 --pack on 合用：写时不收纳；显式 pack_batch 命令一次收全卷（D2-b）\n"
        "  --pack-every <N>                   与 --pack on 合用：写后批量收纳触发面（默认 0=关）：关闭时只累计，\n"
        "                                     满 N 次合格关闭后一次全卷 batch 收全卷（D2-b；不改 pack 语义）\n"
        "                                     接入前行为**逐字不变**；on = 装整包镜像缓冲 +\n"
        "                                     host.release_cooled（两条通道同时打开）。\n"
        "  --cool-idle-ms <N>                 B2：冷却闸门**冷却期阈值**（默认 1 ms）。**0 = 未给定**\n"
        "                                     ⇒ 闸门如实 INVALID_ARG 且一个簇都不放（不是\"冷却期 0\"）。\n"
        "  --cool-usage-permille <N>          B2：冷却闸门**水位阈值**（默认 1000‰；0 = 未给定）。\n"
        "  --cool-require-both <0|1>          B2：1 = 时间 ∧ 水位（规范口径，默认）；0 = 或（负对照入口）。\n"
        "  --device-block-size <B>            设备自述块大小（默认 512）\n"
        "\n"
        "B5 真机（--disk 模式**强制**三件套；全部在打开任何写句柄之前）：\n"
        "  --expect-model <M>                 型号**逐字节**比对（--disk 模式**必填**；与序列号构成双身份）\n"
        "  --expect-bytes <N>                 形状判据的容量期望（默认=自动：用设备自报值 + 分区上界交叉校验）\n"
        "  --expect-sector-size <N>           形状判据的逻辑扇区（默认 512）\n"
        "  --i-know-this-erases-the-disk      破坏性双确认的**后一半**（前一半 = 环境变量 STFS_DESTRUCTIVE_OK=1）\n"
        "  --selftest-identity \"N|MODEL|SERIAL|SIZE[@SECTOR]|PARTITIONS|ISBOOT|ISSYSTEM|STFS_PARTS\"\n"
        "                                     离线自测：身份用**注入值**、介质用 --image（本进程不打开物理设备）\n"
        "  --bad-lba <L> --bad-count <N>      出厂坏道区间（绝对 LBA / 扇区数）：从可用簇集**挖掉**；\n"
        "                                     任何落进去的读写 ⇒ 如实 IO 错误 + 判红（--bad-carve off 仅 L2 负对照）\n"
        "  maplba <cluster>                   只读：打印该簇的卷内相对 LBA / 介质绝对 LBA\n"
        "  badprobe                           设备级守卫负对照：对坏道区间读/写各一次，**都必须被拒**（零写）\n"
        "  --scenario realdisk[-l1|-l2|-l3|-l4]\n"
        "                                     B5 真机场景：L1 延迟基线（只记录）/ L2 坏道负对照 /\n"
        "                                     L3 整卷功能序列 / L4 掉电式一致性（卸卷重挂后逐字节复读）\n"
        "\n"
        "子命令（★ 名字 / 读写属性 / 这段帮助**都只来自一张表** use_cmds[]）：\n",
        (unsigned)USE_DEFAULT_CLUSTER);
    {
        size_t ci;

        for (ci = 0u; ci < USE_CMD_COUNT; ci++) {
            const use_cmd_t *c = &use_cmds[ci];
            size_t left;

            if (c->name == NULL) {
                printf("%s\n", c->args);   /* 纯展示行：原样打印（如 --recycle） */
                continue;
            }
            if (c->desc == NULL) {
                continue;               /* 不列进帮助（--scenario 在「B5 真机」段讲） */
            }
            if (c->desc[0] == '\0') {
                printf("  %s%s\n", c->name, c->args);
                continue;
            }
            if (c->desc[0] == '\n') {
                /* 多行描述自带续行缩进（37 空格），不走右列对齐 */
                printf("  %s%s%s\n", c->name, c->args, c->desc);
                continue;
            }
            left = strlen(c->name) + strlen(c->args);
            if (2u + left + 1u >= (size_t)USE_CMD_DESC_COL) {
                printf("  %s%s  %s\n", c->name, c->args, c->desc);
            } else {
                printf("  %s%s%*s%s\n", c->name, c->args,
                       (int)((size_t)USE_CMD_DESC_COL - 2u - left - 1u), "", c->desc);
            }
        }
    }
    printf(
        "  [--reqmerge on|off] <任意读写命令> ★判据②：30 层的**顺序请求合并**（默认 off = 逐簇旧路径，\n"
        "                                     读数逐字不变）。on 时把整簇连续段合成一次设备请求（窗口\n"
        "                                     128 KiB；暂存用簇工作区超出 1 簇的富余，本工具按窗口给足\n"
        "                                     = 34 簇 / 136 KiB）。⚠ 只作用于\"一次调用跨多簇\"的\n"
        "                                     stfs_st_read/write —— 40 的顺序数据写是分批入口，不受它影响\n"
        "  [--wcwin on|off] <任意读写命令>   ★task-127（判据② 第二半）：30 层的**提交窗口写合并**\n"
        "                                   （默认 off = 逐簇下发，读数与改前逐字相同）。窗口内整簇、\n"
        "                                   簇对齐的写按 LBA 升序攒着，关窗时相邻簇拼成一次设备写。\n"
        "                                   能不能装由 --scratch-kb 决定（默认 34 簇工作区 ⇒ 33 槽）。\n"
        "  [--scratch-kb N] <任意命令>       ★判据②（调用方内存预算）：给 30 的簇工作区 N KiB。\n"
        "                                     0 = 关回 1 簇（staging=0 ⇒ 写合并自动退回逐簇，读数逐字\n"
        "                                     回到改前）；不给 = 按 30 的合并窗口给足（4 KiB 簇 ⇒ 34 簇）。\n"
        "                                     与 --reqmerge 独立：预算决定\"能不能合并\"，开关决定\"做不做\"\n"
        "  [--io-batch-kb N] <任意写命令>     ★判据②（工具侧档位）：40 的**批写预算**（0..256 KiB）。\n"
        "                                     默认 128 KiB = 驱动 STFS_WIN_IO_BATCH_BYTES（不是新口径），\n"
        "                                     32 簇/次（putpat 1 MiB：数据写 9 次）；显式 0 = 关回 40 的\n"
        "                                     保守 8 簇（32 KiB/次，数据写 33 次 = 改前读数，回退口径）。\n"
        "                                     显式 N 才钉住 putfile 的速率动态调整。\n"
        "                                     **这是 putpat 唯一有效的批写杠杆**\n"
        "  [--journal-wire] <任意写命令>      R-b：宿主装配层接线（40 提交点 → 50 日志桥）；\n"
        "                                     挂载后绑定 + 注册回调，命令跑完打印\n"
        "                                     journal_wire_result（条目数前后对比）\n"
        "  [--dump-unwritten] <任意命令>      ④：打印 30 层未写窗口表（unwritten_n /\n"
        "                                     fallback_zero / 每条区间）；只读观测\n"
        "\n"
        "内存与上限（**如实**）：\n"
        "  · `put`/`get`/`putpat` 把整个文件放宿主缓冲 ⇒ 单文件 ≤ %u B。\n"
        "  · `putfile`/`getfile` **流式**：每次只搬 1×%u B，文件多大都不增加内存 ⇒\n"
        "    单文件上限由**卷剩余空间**决定（实现侧无 2000 B / 8 MiB 的墙；B8 起内联上限 1992 B）。\n"
        "  · 数据 ≤ %u B 放对象载荷内；更大 ⇒ 自动改走**独立簇块链**（§5.14.1 第 2 条）。\n"
        "  · `file_read` 现按链读回（`get` 会把它与盘上独立读回**两条路径**都比对）。\n"
        "  · 路径解析不在 40：本工具逐级解析，单分量名 ≤ %u B。\n",
        (unsigned)USE_FILE_MAX_BYTES,
        (unsigned)USE_STREAM_CHUNK, (unsigned)USE_FILE_DATA_MAX, (unsigned)STFS_META_MAX_NAME_BYTES);
}

int main(int argc, char **argv)
{
    use_vol_t v;
    /* ★崩溃也要留证据：stdout 全无缓冲（否则崩溃丢缓冲，只看到 0 字节输出）。 */
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *op = NULL;
    const char *arg1 = NULL, *arg2 = NULL, *arg3 = NULL;
    const char *outpath = NULL;
    uint64_t bytes = 0u, at_lba = 0u, mib = 0u;
    uint64_t rw_offset = 0u, rw_len = 0u;
    uint32_t seed = 0x1234u;
    uint32_t interrupt_at = STFS_JOURNAL_NO_INTERRUPT;   /* checkpoint --interrupt-at N */
    int have_seed = 0, recursive = 0, have_len = 0;
    int no_probe = 0, lie_offset = 0, stop_after_offset = 0;
    uint32_t dg_mode = USE_DEFRAG_JOURNAL_OK;
    /* rescue：默认 = 只勘察元数据面、几何分 3 片（≥ 2 片才谈得上"账目互相印证"）。 */
    uint32_t rescue_zones = 3u;
    uint32_t rescue_intent = STFS_JOURNAL_RESCUE_SURVEY;
    uint32_t rescue_planes = STFS_JOURNAL_RESCUE_PLANE_METADATA;
    int fp_reset = 0;              /* footprint --reset */
    uint64_t fp_file = 0u;         /* footprint --file <id> */
    stfs_status_t rc;
    int i, ret = 0;

    /* ★伪装坏簇块：环境变量等价入口（默认关；只在显式设置时生效）。 */
    {
        if (getenv("STFS_DEBUG_IO") != NULL) { g_dbg_io = 1; }
        const char *el = getenv("STFS_INJECT_BAD_LBA");
        const char *er = getenv("STFS_INJECT_BAD_RANGE");
        if (el != NULL && el[0] != '\0') {
            g_inject_lba = (uint64_t)strtoull(el, NULL, 10);
            g_inject_count = 1ull;
        }
        if (er != NULL && er[0] != '\0') {
            const char *colon = strchr(er, ':');
            if (colon != NULL) {
                g_inject_lba = (uint64_t)strtoull(er, NULL, 10);
                g_inject_count = (uint64_t)strtoull(colon + 1, NULL, 10);
            }
        }
    }

    memset(&v, 0, sizeof(v));
    v.cluster_size = USE_DEFAULT_CLUSTER;
    v.device_block_size = 512u;
    v.disk_no = STFS_PHYS_DISK_UNSET;
    v.mhandle = STFS_HANDLE_INVALID;
    v.bad_carve = 1u;          /* B5：坏道区间默认从可用簇集**挖掉** */

    if (argc < 2) {
        usage();
        return 2;
    }
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--image") == 0 && i + 1 < argc) {
            /*
             * B5：`--image` 也可以与 `--disk N --selftest-identity` 同用 —— 那时它只是
             * **离线自测的介质**，载体类型仍必须是 PHYS（走真盘判定与装配路径）。
             * 故这里只在"还没有显式声明载体"时才把载体定成 IMAGE，**不看 argv 顺序**。
             */
            v.image_path = argv[++i];
            if (v.kind == CARRIER_NONE) {
                v.kind = CARRIER_IMAGE;
            }
        } else if (strcmp(a, "--disk") == 0 && i + 1 < argc) {
            v.kind = CARRIER_PHYS; v.disk_no = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--expect-serial") == 0 && i + 1 < argc) {
            v.expect_serial = argv[++i];
        } else if (strcmp(a, "--expect-model") == 0 && i + 1 < argc) {
            /* B5 双身份：型号也要逐字节比对（与序列号同一条判据） */
            v.expect_model = argv[++i];
        } else if (strcmp(a, "--expect-bytes") == 0 && i + 1 < argc) {
            /* 形状判据的容量期望（0 = 用场景默认 931.51 GiB） */
            v.expect_bytes = (uint64_t)strtoull(argv[++i], NULL, 10);
            v.expect_bytes_given = 1u;
        } else if (strcmp(a, "--expect-sector-size") == 0 && i + 1 < argc) {
            v.expect_sector = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, STFS_PHYS_DESTRUCTIVE_FLAG) == 0) {
            /* 破坏性双确认的**后一半**（前一半是环境变量 STFS_DESTRUCTIVE_OK=1） */
            v.erase_ack = 1u;
        } else if (strcmp(a, "--deep-scan") == 0) {
            g_deep_scan = 1;   /* 显式要求全卷坏簇扫描（默认关：15M 簇 ≈ 48 s） */
        } else if (strcmp(a, "--inject-bad-lba") == 0 && i + 1 < argc) {
            g_inject_lba = (uint64_t)strtoull(argv[++i], NULL, 10);
            g_inject_count = 1ull;
        } else if (strcmp(a, "--inject-bad-range") == 0 && i + 1 < argc) {
            const char *rg = argv[++i];
            const char *colon = strchr(rg, ':');
            if (colon == NULL) {
                fprintf(stderr, "--inject-bad-range 需要 A:C 形式（起始 LBA:块数）\n");
                return 2;
            }
            g_inject_lba = (uint64_t)strtoull(rg, NULL, 10);
            g_inject_count = (uint64_t)strtoull(colon + 1, NULL, 10);
        } else if (strcmp(a, "--selftest-identity") == 0 && i + 1 < argc) {
            /* 离线自测：身份用注入值、介质仍用 --image（**不打开任何物理设备**） */
            v.selftest_identity = argv[++i];
        } else if (strcmp(a, "--scenario") == 0 && i + 1 < argc) {
            v.scenario = argv[++i];
        } else if (strcmp(a, "--bad-lba") == 0 && i + 1 < argc) {
            v.bad_lba = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--bad-count") == 0 && i + 1 < argc) {
            v.bad_count = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--bad-carve") == 0 && i + 1 < argc) {
            /* 默认 on：把区间从可用簇集挖掉；off = L2 负对照专用（故意不挖） */
            const char *m2 = argv[++i];

            if (strcmp(m2, "on") == 0 || strcmp(m2, "1") == 0) {
                v.bad_carve = 1u;
            } else if (strcmp(m2, "off") == 0 || strcmp(m2, "0") == 0) {
                v.bad_carve = 0u;
            } else {
                fprintf(stderr, "--bad-carve 只认 on|off（收到 \"%s\"）\n", m2);
                return 2;
            }
        } else if (strcmp(a, "--io-timeout-ms") == 0 && i + 1 < argc) {
            v.io_timeout_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
            /* 透明（P4）：覆盖默认时**必须**打印生效值；默认值本身不动（AC-20.2 ✓）。 */
            printf("io: timeout_ms=%u（覆盖默认 %u ms；AC-20.2 的 100 ms 语义不变）\n",
                   (unsigned)v.io_timeout_ms, (unsigned)STFS_SAFEPATH_IO_TIMEOUT_MS);
        } else if (strcmp(a, "--rows") == 0 && i + 1 < argc) {
            /* 调用方愿给的主体表行内存（行数）；0/缺省 = 用默认（暂存区主体槽）。 */
            v.rows_wanted = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--map-scope") == 0 && i + 1 < argc) {
            /* ★批 1-①：range（默认）= 校验/装载只覆盖本次读的块范围（+最小 8 块）；
             * full = 逐字回到改前的整图校验（自检/verify/scrub/负对照）。 */
            i += 1;
            if (strcmp(argv[i], "full") == 0) {
                g_map_scope_full = 1;
            } else if (strcmp(argv[i], "range") == 0) {
                g_map_scope_full = 0;
            } else {
                fprintf(stderr, "--map-scope 只接受 range|full（给的是 %s）\n", argv[i]);
                return 2;
            }
        } else if (strcmp(a, "--io-batch-kb") == 0 && i + 1 < argc) {
            /* ★判据②（工具侧档位）：钉住 40 的批写预算（KiB）。默认 0 = 不给 ⇒ 40 的保守 8 簇。 */
            unsigned long kb = strtoul(argv[++i], NULL, 10);

            if (kb > 256u) {
                fprintf(stderr, "--io-batch-kb 只接受 0..256（0 = 关回 40 的保守 8 簇；收到 %lu）\n", kb);
                return 2;
            }
            g_io_batch_kb = (uint32_t)kb;
            g_io_batch_pin = (kb != 0u) ? 1 : 0;
        } else if (strcmp(a, "--reqmerge") == 0 && i + 1 < argc) {
            /* ★判据②：顺序请求合并（默认 off ⇒ 与库内默认 0 完全一致；读数逐字不变）。 */
            const char *m2 = argv[++i];

            if (strcmp(m2, "on") == 0 || strcmp(m2, "1") == 0) {
                g_reqmerge = 1;
            } else if (strcmp(m2, "off") == 0 || strcmp(m2, "0") == 0) {
                g_reqmerge = 0;
            } else {
                fprintf(stderr, "--reqmerge 只认 on|off（收到 \"%s\"）\n", m2);
                return 2;
            }
        } else if (strcmp(a, "--wcwin") == 0 && i + 1 < argc) {
            const char *m3 = argv[++i];

            if (strcmp(m3, "on") == 0) {
                g_wcwin = 1;
            } else if (strcmp(m3, "off") == 0) {
                g_wcwin = 0;
            } else {
                fprintf(stderr, "--wcwin 只认 on|off（收到 \"%s\"）\n", m3);
                return 2;
            }
        } else if (strcmp(a, "--scratch-kb") == 0 && i + 1 < argc) {
            /* ★判据②（调用方内存预算）：0 = 关回 1 簇；N = N KiB（不足 1 簇按 1 簇）。默认不给 = 按 30 的宏给足。 */
            char *end = NULL;
            unsigned long kb = strtoul(argv[++i], &end, 10);

            if (end == NULL || *end != 0 || kb > 1024ul) {
                fprintf(stderr, "--scratch-kb 只接受 0..1024（0 = 关回 1 簇；收到 \"%s\"）\n", argv[i]);
                return 2;
            }
            g_scratch_kb = (int)kb;
        } else if (strcmp(a, "--pack-every") == 0 && i + 1 < argc) {
            /* 严格十进制 u32：只允许纯数字字符（拒前导 -/+、空白、0x、非数字），再用
             * strtoull + errno 接住溢出；最后按 64 位上限判 >0xFFFFFFFF（Windows 的
             * unsigned long 是 32 位，不能用 ev > 0xFFFFFFFFul —— 恒假且 "-1" 会回绕成
             * 4294967295）。 */
            const char *sv = argv[++i];
            const char *p;
            char *end = NULL;
            unsigned long long ev;

            if (sv[0] == '\0') {
                fprintf(stderr, "--pack-every 只接受十进制 0..4294967295（收到空串）\n");
                return 2;
            }
            for (p = sv; *p != '\0'; p++) {
                if (*p < '0' || *p > '9') {
                    fprintf(stderr, "--pack-every 只接受十进制 0..4294967295（收到 \"%s\"）\n", sv);
                    return 2;
                }
            }
            errno = 0;
            ev = strtoull(sv, &end, 10);
            if (errno != 0 || end == NULL || *end != '\0' || ev > 0xFFFFFFFFull) {
                fprintf(stderr, "--pack-every 只接受十进制 0..4294967295（收到 \"%s\"）\n", sv);
                return 2;
            }
            g_pack_every = (uint32_t)ev;
        } else if (strcmp(a, "--pack-batch") == 0) {
            g_pack_batch = 1;
        } else if (strcmp(a, "--pack") == 0 && i + 1 < argc) {
            /* B2 6-α：pack 面总开关（默认 off ⇒ 接入前行为逐字不变）。 */
            const char *m = argv[++i];

            if (strcmp(m, "on") == 0 || strcmp(m, "yes") == 0 || strcmp(m, "1") == 0) {
                g_pack_on = 1;
            } else if (strcmp(m, "off") == 0 || strcmp(m, "no") == 0 || strcmp(m, "0") == 0) {
                g_pack_on = 0;
            } else {
                fprintf(stderr, "--pack 只认 on|off（收到 \"%s\"）\n", m);
                return 2;
            }
        } else if (strcmp(a, "--cool-idle-ms") == 0 && i + 1 < argc) {
            g_cool_idle_ms = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--cool-usage-permille") == 0 && i + 1 < argc) {
            g_cool_usage_permille = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--cool-require-both") == 0 && i + 1 < argc) {
            g_cool_require_both = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--skip-recovery") == 0) {
            /* 显式要求跳过恢复：库侧据此答 UNKNOWN（NEEDS_REPLAY 的唯一诚实生产者）。 */
            g_skip_recovery = 1u;
        } else if (strcmp(a, "--range-only") == 0) {
            v.range_only = 1u;
        } else if (strcmp(a, "--journal-wire") == 0) {
            /* R-b：宿主装配层接线（40 提交点 → 50 日志桥）。不设 ⇒ 库内默认零行为变化。 */
            g_wire_on = 1u;
        } else if (strcmp(a, "--dump-unwritten") == 0) {
            /* ④ 宿主观测面（只读）：操作结束/挂载后打印未写窗口表。不改库、不改判据。 */
            g_dump_unwritten = 1u;
        } else if (strcmp(a, "--allow-stfs-partition") == 0) {
            v.allow_stfs_part = 1u;   /* opt-in：接受"盘上只有合法 StFS MBR 分区" */
        } else if (strcmp(a, "--start-lba") == 0 && i + 1 < argc) {
            uint64_t lba = 0ull;

            i += 1;
            if (use_arg_u64(argv[i], &lba) == 0) {
                fprintf(stderr, "--start-lba 只接受十进制扇区号（收到 \"%s\"）\n", argv[i]);
                return 2;
            }
            v.start_lba = lba;
            v.start_lba_given = 1u;      /* ★#24-B1：以"出现过"为准 —— 0 本身是合法值 */
        } else if (strcmp(a, "--count-sectors") == 0 && i + 1 < argc) {
            uint64_t n = 0ull;

            i += 1;
            if (strcmp(argv[i], "auto") == 0) {
                /* 显式字面量：用卷视图容量（= 旧版数值 0 的**行为**，但不再能被 0 误触发）。 */
                v.count_sectors_decl = 0ull;
                v.count_sectors_auto = 1u;
            } else if (use_arg_u64(argv[i], &n) != 0 && n != 0ull) {
                v.count_sectors_decl = n;
            } else {
                /* ★#24-B1：0 扇区**不是**合法分区长度；旧版把它当"未给"⇒ 静默退化成"整个介质"，
                 * 正是帮助里警告的"簇空间伸到分区之外（真盘上即写别的分区）"。 */
                fprintf(stderr,
                        "--count-sectors \"%s\"：不是合法的分区长度（0 扇区不是分区）。\n"
                        "  给真实长度（真盘=1953523120）；要\"用卷视图容量\"请显式写 auto。\n",
                        argv[i]);
                return 2;
            }
        } else if (strcmp(a, "--cluster") == 0 && i + 1 < argc) {
            v.cluster_size = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--device-block-size") == 0 && i + 1 < argc) {
            v.device_block_size = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--seed") == 0 && i + 1 < argc) {
            seed = (uint32_t)strtoul(argv[++i], NULL, 10); have_seed = 1;
        } else if (strcmp(a, "--out") == 0 && i + 1 < argc) {
            outpath = argv[++i];
        } else if (strcmp(a, "--at-lba") == 0 && i + 1 < argc) {
            at_lba = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--recursive") == 0) {
            recursive = 1;
        } else if (strcmp(a, "--no-probe") == 0) {
            /* defrag 负对照：拔掉 50/40 实测探针 ⇒ 70-G 必须报 NOT_WIRED 且一个簇都不放 */
            no_probe = 1;
        } else if (strcmp(a, "--lie-offset") == 0) {
            /* defrag-journal 负对照：谎报目标簇（与 50 读回的值不符）⇒ 必须 OFFSET_MISMATCH */
            lie_offset = 1;
        } else if (strcmp(a, "--stop-after-offset") == 0) {
            /* defrag-journal 负对照：逐点中断在"偏移已更新、旧区未释放"⇒ 必须自洽 */
            stop_after_offset = 1;
        } else if (strcmp(a, "--regions") == 0 && i + 1 < argc) {
            /* rescue：几何分片数（包 30 划分；0 / 越界由 50 明确拒 ⇒ 非 0 退出） */
            rescue_zones = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--repair") == 0) {
            /* rescue 负对照：**写意图**。本工具只读装载 ⇒ 必然 READ_ONLY（非 0 退出） */
            rescue_intent = STFS_JOURNAL_RESCUE_REPAIR;
        } else if (strcmp(a, "--payload") == 0) {
            /* rescue 负对照：载荷面不在抢救入口 ⇒ NOT_SUPPORTED，但元数据面已先做完 */
            rescue_planes |= STFS_JOURNAL_RESCUE_PLANE_PAYLOAD;
        } else if (strcmp(a, "--reset") == 0) {
            /* footprint：读一次遥测并**结清**（清零在册环与累计计数） */
            fp_reset = 1;
        } else if (strcmp(a, "--file") == 0 && i + 1 < argc) {
            /* footprint：按身份查**最新**一条脚印（0 = 不查：按身份查 0 本身不成立） */
            fp_file = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--snapshot") == 0 && i + 1 < argc) {
            /* B4-①：挂快照视图（只读）。与 --subvol 互斥（实现侧会如实拒绝）。 */
            g_view_snapshot = (stfs_snapshot_id_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--subvol") == 0 && i + 1 < argc) {
            g_view_subvol = (stfs_subvol_id_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--clone-full") == 0) {
            g_clone_full = 1u;
        } else if (strcmp(a, "--refcount") == 0) {
            g_refcount_on = 1u;
        } else if (strcmp(a, "--sparse") == 0) {
            /* task-166：put/putpat/putfile 的写走 sparse=1（全零块不分配簇）。 */
            g_sparse = 1u;
        } else if (strcmp(a, "--recycle") == 0 && i + 1 < argc) {
            const char *m = argv[++i];

            if (strcmp(m, "on") == 0) {
                g_recycle_set = 1u;
                g_recycle_on = 1u;
                if (g_recycle_grace == 0u) {
                    g_recycle_grace = (uint64_t)STFS_META_RECYCLE_DEFAULT_GRACE_SECONDS;
                }
            } else if (strcmp(m, "off") == 0) {
                g_recycle_set = 1u;
                g_recycle_on = 0u;
            } else {
                fprintf(stderr, "--recycle 只接受 on|off\n");
                return 2;
            }
        } else if (strcmp(a, "--recycle-grace") == 0 && i + 1 < argc) {
            g_recycle_set = 1u;
            g_recycle_grace = (uint64_t)strtoull(argv[++i], NULL, 10);   /* 0 = 立即回收 */
        } else if (strcmp(a, "--interrupt-at") == 0 && i + 1 < argc) {
            /* checkpoint 的中断点注入（负对照面；默认 STFS_JOURNAL_NO_INTERRUPT = 不注入） */
            interrupt_at = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--src-offset") == 0 && i + 1 < argc) {
            g_src_offset = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--offset") == 0 && i + 1 < argc) {
            rw_offset = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(a, "--len") == 0 && i + 1 < argc) {
            rw_len = (uint64_t)strtoull(argv[++i], NULL, 10); have_len = 1;
        } else if (a[0] == '-' && a[1] != '\0') {
            /*
             * ★#24-B2：未知参数必须在**碰介质之前**拒。
             *   改前这个分支落到下面的位置参数（op/arg1/arg2/arg3），于是：
             *   先按 RW 打开并挂载介质、打印 mount()/geometry:/watermark 全表，
             *   最后才在分派处报"未知子命令"——在真盘上等于"先拿到可写句柄，
             *   再告诉用户参数不合法"，违反"宁可没做成，不可做一半"。
             *   同一条判定也覆盖"已知参数但没给取值"（如末尾孤零零的 --image）：
             *   那种输入同样不许走到 opens。
             */
            fprintf(stderr, "未知参数（或缺少取值）：%s\n"
                            "  参数校验在打开介质之前完成；未打开任何介质、未写任何字节。\n", a);
            return 2;
        } else if (op == NULL) {
            op = a;
        } else if (arg1 == NULL) {
            arg1 = a;
        } else if (arg2 == NULL) {
            arg2 = a;
        } else if (arg3 == NULL) {
            arg3 = a;            /* B4：snapshot clone <snapid> <name> [full|cow] */
        } else {
            fprintf(stderr, "参数过多：%s\n", a);
            return 2;
        }
    }
    if (g_inject_count != 0ull) {
        printf("inject_bad: lba=%llu count=%llu rc=%d (IO_BAD) —— 测试设施，默认关\n",
               (unsigned long long)g_inject_lba, (unsigned long long)g_inject_count,
               (int)STFS_ERR_IO_BAD);
    }
    if (getenv("STFS_FORCE_ARENA") != NULL) { stfs_debug_force_arena = 1; }
    /*
     * ★判据②：打开顺序请求合并。默认 off ⇒ **不调用**库内 setter（库内初值就是 0，同一件事）。
     * 显式 on 时**打印生效值**：读数必须能自证是哪个档位、窗口多大、staging 有多少，
     * 否则"开关开了但没合并"与"开关根本没生效"在输出上无法区分（这两件事必须分得开）。
     */
    if (g_reqmerge != 0) {
        uint32_t cl = (v.cluster_size != 0u) ? v.cluster_size : (uint32_t)USE_DEFAULT_CLUSTER;
        uint32_t sb = (g_scratch_kb < 0)
                          ? STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(cl)
                          : (g_scratch_kb == 0
                                 ? cl
                                 : ((((uint32_t)g_scratch_kb * 1024u) < cl)
                                        ? cl : ((uint32_t)g_scratch_kb * 1024u)));
        uint32_t staging = (sb > cl) ? (sb - cl) : 0u;

        stfs_st_reqmerge_set(1);
        printf("reqmerge: on  窗口=%u B  簇工作区=%u B（%u 簇 = 基础 1 + staging %u）%s\n",
               (unsigned)STFS_ST_REQMERGE_WINDOW_BYTES, (unsigned)sb,
               (unsigned)(sb / cl),
               (staging == 0u) ? 0u : (unsigned)(staging / cl),
               (staging == 0u) ? "  ⚠ staging=0 ⇒ 写合并不生效（--scratch-kb 0）" : "");
    }
    if (g_wcwin != 0) {
        uint32_t clw = (v.cluster_size != 0u) ? v.cluster_size : (uint32_t)USE_DEFAULT_CLUSTER;
        /* 这里的 staging 是**将要**给 30 的工作区（与 vol_open 同一份算式的常量），
         * 不是当前已打开卷的读数 —— 参数在开卷之前就解析完（读数真值在 wcwin-count 行）。 */
        uint32_t sbw = (g_scratch_kb < 0)
                          ? STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(clw)
                          : ((g_scratch_kb == 0) ? clw : (uint32_t)g_scratch_kb * 1024u);
        uint32_t stagw = (sbw > clw) ? (sbw - clw) : 0u;

        stfs_st_write_window_set(1);
        printf("wcwin: on  staging=%u B（%u 槽 = 整簇写的缓冲）%s\n",
               (unsigned)stagw, (unsigned)((stagw == 0u) ? 0u : (stagw / clw)),
               (stagw == 0u) ? "  ⚠ staging=0 ⇒ 窗口不生效（--scratch-kb 0）" : "");
    }
    if (g_io_batch_kb != 0u) {
        uint32_t cl2 = (v.cluster_size != 0u) ? v.cluster_size : (uint32_t)USE_DEFAULT_CLUSTER;
        uint32_t n2 = (g_io_batch_kb * 1024u) / (uint32_t)STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(cl2);

        printf("io-batch: %u KiB（%s；一次设备写最多 %u 簇）\n",
               (unsigned)g_io_batch_kb,
               (g_io_batch_pin != 0) ? "显式钉住 ⇒ putfile 的动态调整不再覆盖"
                                     : "默认值，与驱动 STFS_WIN_IO_BATCH_BYTES 同值",
               (unsigned)n2);
    }
    if (op == NULL && v.scenario != NULL) {
        op = "scenario";        /* --scenario 自带动作（L1~L4），不需要再给子命令 */
    }
    if (op == NULL) {
        usage();
        return 2;
    }
    /* ★命令名与读写属性都来自 use_cmds[]（唯一来源），并且**在任何介质打开/挂载之前**校验。
     *   原来这里是两份手写 strcmp 白名单：未知名字不匹配任何一条 ⇒ `g_cur_write_cmd` 与
     *   `v.readonly_cmd` 双双留 0 ⇒ 落到写块（水印 + 分配器重建 + RW 挂载），最后才在分派链
     *   末尾报"未知子命令"。实测：命令名打错一个词，128 MiB 卷镜像的 SHA-256 会变。
     *   现在未知名字在这里就死，介质一个字节都没碰。 */
    {
        const use_cmd_t *cmd = use_cmd_find(op);

        if (cmd == NULL) {
            fprintf(stderr, "未知子命令：%s\n"
                            "  命令名在打开介质之前校验；未打开介质、未写任何字节。\n", op);
            usage();
            return 2;
        }
        g_cur_write_cmd = ((cmd->flags & USE_CMD_RW) != 0u) ? 1u : 0u;
        v.readonly_cmd  = ((cmd->flags & USE_CMD_RO) != 0u) ? 1u : 0u;
        /* --scenario 自带动作且会真实写盘 ⇒ 一律按写命令处理（与 op 是否只读无关）。 */
        if (v.scenario != NULL) {
            g_cur_write_cmd = 1u;
        }
    }
    /* 不可能成立的组合在入口拒：--journal-wire 需要写盘（wire_attach 在 RW 挂载里）。 */
    if (v.readonly_cmd != 0u && g_wire_on != 0u) {
        fprintf(stderr, "拒绝：--journal-wire 需要写盘（会在 RW 挂载后接线），"
                        "不能配只读命令 %s；请改用写命令\n", op);
        return use_exit(&v, 2);
    }
    /* footprint 是**纯内存面遥测**（包 70 的脚印环）：不碰任何介质 ⇒ 在介质硬闸**之前**
     * 分派。它没有"卷"，要求 `--image/--disk` 只会逼用户编一个假介质（那才是造假）。 */
    if (strcmp(op, "footprint") == 0) {
        return cmd_footprint(fp_reset, fp_file);
    }
    if (v.kind == CARRIER_NONE) {
        fprintf(stderr, "必须显式声明介质：--image <path> 或 --disk <N> --expect-serial <SN>\n");
        return 2;
    }
    if (v.scenario != NULL && strcmp(v.scenario, "realdisk") != 0 &&
        strcmp(v.scenario, "realdisk-l1") != 0 && strcmp(v.scenario, "realdisk-l2") != 0 &&
        strcmp(v.scenario, "realdisk-l3") != 0 && strcmp(v.scenario, "realdisk-l4") != 0) {
        fprintf(stderr, "--scenario 只认 realdisk | realdisk-l1 | -l2 | -l3 | -l4（收到 \"%s\"）\n",
                v.scenario);
        return 2;
    }
    if (v.kind == CARRIER_PHYS && (v.expect_serial == NULL || v.expect_serial[0] == '\0')) {
        fprintf(stderr, "物理盘必须给 --expect-serial（序列号硬闸；fail closed）\n");
        return 2;
    }
    /*
     * B5：`--disk N` 模式**强制三件套**（序列号 + 型号是"双身份"，都要逐字节比对）。
     * 双确认（env + 旗标）**不在这里**预先拦：它必须走同一条护栏判定（DENY_CONFIRM / rc=4），
     * 否则"缺双确认必拒"这条判据就变成了"CLI 顺手挡一下"，离线自测也测不到它。
     */
    if (v.kind == CARRIER_PHYS && (v.expect_model == NULL || v.expect_model[0] == '\0')) {
        fprintf(stderr, "物理盘必须给 --expect-model（B5 双身份：型号与序列号都逐字节比对；"
                        "fail closed）\n");
        return 2;
    }
    if (strcmp(op, "media-bulk") == 0 && arg1 != NULL) {
        mib = (uint64_t)strtoull(arg1, NULL, 10);
    }

    /* —— 打介质 / 建卷视图 —— */
    rc = (v.kind == CARRIER_PHYS) ? carrier_open_phys(&v) : carrier_open_image(&v);
    if (rc != STFS_OK) {
        return (v.exit_code != 0u) ? (int)v.exit_code : 1;
    }
    /*
     * B5 坏道区间守卫（`--bad-lba/--bad-count`）**必须在 carrier_view 之前装**：
     * 偏移视图（start_lba != 0）会按值复制介质设备描述符，晚装就漏掉偏移路径。
     */
    use_badguard_install(&v);
    rc = carrier_view(&v);
    if (rc != STFS_OK) {
        return use_exit(&v, 1);
    }
    /*
     * B5：坏道区间先做**纯几何**校验（不需要簇映射，也不需要挂载）：区间必须完整落在卷内。
     * 放在这里而不是"分配器重建时"：`probe/ledger` 这类只读命令根本不重建分配器，
     * 若只在重建时校验，一个越界的 --bad-lba 会被只读命令静默接受（那是漏判）。
     */
    if (v.bad_count != 0u) {
        uint64_t vol_end = v.start_lba + v.volume_sectors;

        if (v.bad_lba == 0ull || v.bad_lba >= vol_end ||
            v.bad_lba + v.bad_count > vol_end) {
            fprintf(stderr, "bad-range: 区间 [%llu, +%llu) **不在卷内**（卷 = [%llu, +%llu)）⇒ 拒\n",
                    (unsigned long long)v.bad_lba, (unsigned long long)v.bad_count,
                    (unsigned long long)v.start_lba, (unsigned long long)v.volume_sectors);
            return use_exit(&v, 2);
        }
    }


    /* media-bulk 只碰介质设备本身 → 不需要卷上下文 */
    if (strcmp(op, "media-bulk") == 0) {
        ret = cmd_media_bulk(&v, (uint32_t)mib, at_lba);
        return use_exit(&v, ret);
    }

    rc = vol_bind(&v);
    if (rc != STFS_OK) {
        return use_exit(&v, 1);
    }


    if (strcmp(op, "probe") == 0) {
        ret = cmd_probe(&v);
        return use_exit(&v, ret);
    }
    if (strcmp(op, "volinfo") == 0) {
        if (arg1 == NULL || strcmp(arg1, "rw") != 0) {
            fprintf(stderr, "volinfo 只收 rw（本命令会写盘，不给看起来只读的形态）\n");
            return use_exit(&v, 2);
        }
        ret = cmd_volinfo(&v);
        return use_exit(&v, ret);
    }
    if (strcmp(op, "identify") == 0) {
        ret = cmd_identify(&v);
        return use_exit(&v, ret);
    }
    if (strcmp(op, "ledger") == 0) {
        ret = cmd_ledger(&v);
        return use_exit(&v, ret);
    }
    /* extents 是**只读**度量（只读挂载 + FILE_EXTENTS ioctl）⇒ 与 probe/ledger 同组，
     * 不走 `vol_mount_rw_safe`（那会带 INIT_TABLES，可能写盘）。 */
    if (strcmp(op, "extents") == 0 && arg1 != NULL) {
        ret = cmd_extents(&v, arg1);
        return use_exit(&v, ret);
    }
    /* recover 同为**只读**（50 恢复探测 + 树自洽 + 重放，零写）⇒ 与 probe/ledger 同组。 */
    if (strcmp(op, "recover") == 0) {
        ret = cmd_recover(&v);
        return use_exit(&v, ret);
    }
    /* rescue 也是**只读**（50 抢救勘察：坏点跳过＋点名、元数据优先、账目守恒）⇒ 同组。
     * 写意图（--repair）在这里必然被 50 拒成 READ_ONLY：装载就是只读的。 */
    if (strcmp(op, "rescue") == 0) {
        ret = cmd_rescue(&v, rescue_zones, rescue_intent, rescue_planes);
        return use_exit(&v, ret);
    }
    /* B5：簇 → LBA 反查（只读；给操作者与自测用） */
    if (strcmp(op, "maplba") == 0) {
        ret = cmd_maplba(&v, arg1);
        return use_exit(&v, ret);
    }
    /* B5：坏道区间的设备级负对照（**只碰该区间一次读+一次写，且写不落地**） */
    if (strcmp(op, "badprobe") == 0) {
        ret = cmd_badprobe(&v);
        return use_exit(&v, ret);
    }
    /*
     * B5 真机场景：**自己管挂载/卸挂**（L3/L4 要在同一进程内重挂），
     * 故必须在下面"通用写块（先挂载再分派）"**之前**分派。
     */
    if (v.scenario != NULL) {
        /* scenario 会真实写盘（mkdir/putpat/truncate/rm）⇒ 不许因为 op=ls 而免双确认。 */
        const char *dok = getenv("STFS_DESTRUCTIVE_OK");

        if (v.kind == CARRIER_PHYS &&
            (dok == NULL || strcmp(dok, "1") != 0 || v.erase_ack == 0u)) {
            fprintf(stderr, "拒绝：--scenario %s 会真实写盘 ⇒ 必须 STFS_DESTRUCTIVE_OK=1 且 "
                            "--i-know-this-erases-the-disk（不看 op 是否只读）\n", v.scenario);
            return use_exit(&v, 4);
        }
        ret = cmd_realdisk(&v);
        return use_exit(&v, ret);
    }

    /*
     * ★只读命令：**真只读挂载**，绝不进通用写块（避免“免了双确认却 RW 挂载”的承诺/行为不一致）。
     *   若某个命令需要写（如 --journal-wire），它就不是只读命令 ⇒ 必须重新要求双确认。
     */
    if (v.readonly_cmd != 0u) {
        stfs_volume_info_t robase;

        rc = vol_mount(&v, 1u, 1u, &robase);
        if (rc != STFS_OK) {
            return use_exit(&v, 1);
        }
        printf("mount(ro): label=\"%s\" cluster=%u read_only=%u（只读命令：未做 RW 挂载、未清只读标志）\n",
               robase.label, (unsigned)robase.cluster_size, (unsigned)v.mctx.read_only);
        if (strcmp(op, "ls") == 0) {
            ret = cmd_ls(&v, (arg1 != NULL) ? arg1 : "/");
        } else if (strcmp(op, "stat") == 0 && arg1 != NULL) {
            ret = cmd_stat(&v, arg1);
        } else if (strcmp(op, "get") == 0 && arg1 != NULL) {
            ret = cmd_get(&v, arg1, have_seed, seed, outpath);
        } else if (strcmp(op, "getfile") == 0 && arg1 != NULL && arg2 != NULL) {
            ret = cmd_getfile(&v, arg1, arg2, rw_offset, have_len, rw_len);
        } else if (strcmp(op, "badbits") == 0) {
            ret = cmd_badbits(&v, arg1, arg2, arg3);
        } else if (strcmp(op, "mountonly") == 0) {
            /* ★2026-12-02：**纯挂载成本的对照**。只完成只读挂载，不做任何目录/文件操作，
             *   随后照常打印 io-count ⇒ 这是把"挂载"与"操作"分开的唯一干净基线。
             *   起因：性能分析里我先用 `stat /nope.bin` 当"什么都不做"的对照，
             *   但那一次**本身就是一次全目录扫描**（miss = 最坏情况），于是把
             *   "每次查找全扫目录"误读成了"挂载贵"。这条命令就是为了不再犯同一个错。 */
            ret = 0;
        } else {
            fprintf(stderr, "只读分派未覆盖命令 %s ⇒ 明确拒绝（绝不退回 RW 挂载）\n", op);
            ret = 2;
        }
        return use_exit(&v, ret);   /* io-count 由 use_exit 统一打（RO/RW 一份口径） */
    }

    /* —— 写类子命令：先算水印，再读写挂载 —— */
    {
        stfs_volume_info_t info;
        rc = vol_mount_rw_safe(&v, &info);
        if (rc != STFS_OK) {
            return use_exit(&v, 1);
        }
        printf("mount(rw): label=\"%s\" cluster=%u tables_present=%u tables_created=%u "
               "read_only=%u\n",
               info.label, (unsigned)info.cluster_size, (unsigned)v.mctx.tables_present,
               (unsigned)v.mctx.status.tables_created, (unsigned)v.mctx.read_only);
    }

    if (strcmp(op, "markbad") == 0 && arg1 != NULL && arg2 != NULL) {
        ret = cmd_markbad(&v, arg1, arg2);
    } else if (strcmp(op, "pack_batch") == 0) {
        ret = cmd_pack_batch(&v);
    } else if (strcmp(op, "mkdir") == 0 && arg1 != NULL) {
        ret = cmd_mkdir(&v, arg1);
    } else if (strcmp(op, "batch") == 0 && arg1 != NULL) {
        ret = cmd_batch(&v, arg1);
    } else if (strcmp(op, "create") == 0 && arg1 != NULL) {
        ret = cmd_create(&v, arg1);
    } else if (strcmp(op, "put") == 0 && arg1 != NULL && arg2 != NULL) {
        ret = cmd_put(&v, arg1, arg2);
    } else if (strcmp(op, "putpat") == 0 && arg1 != NULL && arg2 != NULL) {
        bytes = (uint64_t)strtoull(arg2, NULL, 10);
        ret = cmd_putpat(&v, arg1, bytes, have_seed ? seed : 1u);
    } else if (strcmp(op, "get") == 0 && arg1 != NULL) {
        ret = cmd_get(&v, arg1, have_seed, seed, outpath);
    } else if (strcmp(op, "putfile") == 0 && arg1 != NULL && arg2 != NULL) {
        ret = cmd_putfile(&v, arg1, arg2, rw_offset, have_len, rw_len);
        /* R1a observable surface (task book section 7): device IO counters for THIS command. */
        printf("io-count: writes=%llu write_bytes=%llu reads=%llu read_bytes=%llu\n",
               (unsigned long long)v.mctx.storage.io_write_calls,
               (unsigned long long)v.mctx.storage.io_write_bytes,
               (unsigned long long)v.mctx.storage.io_read_calls,
               (unsigned long long)v.mctx.storage.io_read_bytes);
    } else if (strcmp(op, "getfile") == 0 && arg1 != NULL && arg2 != NULL) {
        ret = cmd_getfile(&v, arg1, arg2, rw_offset, have_len, rw_len);
    } else if (strcmp(op, "truncate") == 0 && arg1 != NULL && arg2 != NULL) {
        ret = cmd_truncate(&v, arg1, (uint64_t)strtoull(arg2, NULL, 10));
    } else if (strcmp(op, "ls") == 0) {
        ret = cmd_ls(&v, arg1);
    } else if (strcmp(op, "stat") == 0 && arg1 != NULL) {
        ret = cmd_stat(&v, arg1);
    } else if (strcmp(op, "rm") == 0 && arg1 != NULL) {
        ret = cmd_rm(&v, arg1, (uint32_t)recursive);
    } else if (strcmp(op, "undelete") == 0 && arg1 != NULL) {
        ret = cmd_undelete(&v, arg1);
    } else if (strcmp(op, "recycle") == 0) {
        ret = cmd_recycle(&v, arg1);
    } else if (strcmp(op, "snapshot") == 0) {
        ret = cmd_snapshot(&v, arg1, arg2, arg3, NULL);
    } else if (strcmp(op, "checkpoint") == 0) {
        ret = cmd_checkpoint(&v, interrupt_at);
    } else if (strcmp(op, "reclaim") == 0) {
        ret = cmd_reclaim(&v, arg1);       /* 可选 <path>：先删 ⇒ 回收有真凭据 */
    } else if (strcmp(op, "alloc") == 0) {
        ret = cmd_alloc(&v, arg1, rw_offset, have_len ? rw_len : 0u);
    } else if (strcmp(op, "defrag") == 0 && arg1 != NULL) {
        ret = cmd_defrag(&v, arg1, (uint32_t)(no_probe != 0 ? 1u : 0u));
    } else if (strcmp(op, "defrag-journal") == 0) {
        /* 三选一（都不给 = 正片）。互斥由这里硬判，避免"两个负对照互相掩盖"。 */
        dg_mode = (lie_offset != 0) ? USE_DEFRAG_JOURNAL_LIE :
                  (stop_after_offset != 0) ? USE_DEFRAG_JOURNAL_STOP :
                  (no_probe != 0) ? USE_DEFRAG_JOURNAL_NOPROBE : USE_DEFRAG_JOURNAL_OK;
        if ((lie_offset != 0) + (stop_after_offset != 0) + (no_probe != 0) > 1) {
            fprintf(stderr, "defrag-journal：--no-probe / --lie-offset / --stop-after-offset "
                            "三选一\n");
            ret = 2;
        } else {
            ret = cmd_defrag_journal(&v, dg_mode);
        }
    } else if (strcmp(op, "compact") == 0 && arg1 != NULL) {
        ret = cmd_compact(&v, arg1);
    } else {
        fprintf(stderr, "%s：参数不足（命令名已在 use_cmds[] 里校验通过，缺参数才会到这里）\n", op);
        usage();
        ret = 2;
    }
    /* B2 6-α：pack 面的**逐次记账**如实打印（只统计"真问过"的次数；`--pack off` 时全 0）。 */
    if (g_pack_on != 0) {
        printf("pack_release: calls=%llu cooled=%llu hot=%llu bad=%llu freed_clusters=%llu "
               "free_reject=%llu free_via_hold=%llu\n",
               (unsigned long long)g_pack_calls, (unsigned long long)g_pack_cooled,
               (unsigned long long)g_pack_hot, (unsigned long long)g_pack_bad,
               (unsigned long long)g_pack_freed_clusters,
               (unsigned long long)v.alloc.free_reject,
               (unsigned long long)v.alloc.free_via_hold);
        if (g_pack_every > 0u && v.volume != STFS_HANDLE_INVALID) {
            uint32_t ev = 0u, pe = 0u, ru = 0u, me = 0u;

            if (stfs_meta_pack_batch_status(v.volume, &ev, &pe, &ru, &me) == STFS_OK) {
                printf("pack_batch_auto: every=%u pending=%u runs=%u members=%u\n",
                       (unsigned)ev, (unsigned)pe, (unsigned)ru, (unsigned)me);
            }
        }
    }
    /* ★2026-12-03 只读取证：追加快路命中/退化分布（判 ③d 用；SET STFS_TRACE_FAST=1 才打印）。 */
    if (getenv("STFS_TRACE_FAST") != NULL) {
        #ifdef STFS_DBG_IO_BANDS
        {
            extern unsigned long long g_stfs_dbg_reads;
            extern unsigned long long g_stfs_dbg_band_n[8];
            extern unsigned long long g_stfs_dbg_band_b[8];
            int _k;
            extern unsigned long long g_stfs_dbg_rmw_reads, g_stfs_dbg_wr_full, g_stfs_dbg_wr_partial;
            fprintf(stderr, "[RDB] reads=%llu rmw=%llu wr_full=%llu wr_partial=%llu",
                    g_stfs_dbg_reads, g_stfs_dbg_rmw_reads, g_stfs_dbg_wr_full, g_stfs_dbg_wr_partial);
            for (_k = 0; _k < 8; _k++) { fprintf(stderr, " b%d=%llu/%lluMiB", _k, g_stfs_dbg_band_n[_k], g_stfs_dbg_band_b[_k] / (1024ull*1024ull)); }
            {
                extern unsigned long long g_stfs_dbg_sz_n[4], g_stfs_dbg_sz_b[4];
                fprintf(stderr, "[RDSZ] n512=%llu/%lluMiB n4k=%llu/%lluMiB n64k=%llu/%lluMiB nbig=%llu/%lluMiB\n",
                        g_stfs_dbg_sz_n[0], g_stfs_dbg_sz_b[0]/(1024ull*1024ull),
                        g_stfs_dbg_sz_n[1], g_stfs_dbg_sz_b[1]/(1024ull*1024ull),
                        g_stfs_dbg_sz_n[2], g_stfs_dbg_sz_b[2]/(1024ull*1024ull),
                        g_stfs_dbg_sz_n[3], g_stfs_dbg_sz_b[3]/(1024ull*1024ull));
            }
            {
                extern unsigned long long g_stfs_dbg_cw_reads;
                fprintf(stderr, "[RDCW] chain_write_reads=%llu\n", g_stfs_dbg_cw_reads);
            }
            fprintf(stderr, "\n");
        }
#endif
#ifdef STFS_DBG_IO_BANDS
        { extern unsigned long long g_stfs_dbg_batch_reads[256]; extern unsigned int g_stfs_dbg_batch_n;
          unsigned int _i; fprintf(stderr, "[RDBATCH] n=%u:", g_stfs_dbg_batch_n);
          for (_i = 0; _i < g_stfs_dbg_batch_n; _i++) fprintf(stderr, " %llu", g_stfs_dbg_batch_reads[_i]);
          { extern unsigned long long g_stfs_dbg_batch_bytes[256];
            fprintf(stderr, " bytes:");
            for (_i = 0; _i < g_stfs_dbg_batch_n; _i++) fprintf(stderr, " %llu", g_stfs_dbg_batch_bytes[_i] / 1024ull); }
          fprintf(stderr, "\n"); }
#endif
#ifdef STFS_DBG_IO_BANDS
        { extern unsigned long long g_stfs_dbg_rr_calls, g_stfs_dbg_rr_bytes;
          fprintf(stderr, "[RDRR] reader_calls=%llu reader_bytes=%llu\n", g_stfs_dbg_rr_calls, g_stfs_dbg_rr_bytes); }
#endif
#ifdef STFS_DBG_IO_BANDS
        { extern unsigned long long g_stfs_dbg_hot_lba[8], g_stfs_dbg_hot_cnt[8]; int _i;
          fprintf(stderr, "[RDHOT]");
          for (_i = 0; _i < 8; _i++) { if (g_stfs_dbg_hot_cnt[_i] != 0ull) fprintf(stderr, " lba%s%llu=%llu", (_i?",":""), g_stfs_dbg_hot_lba[_i], g_stfs_dbg_hot_cnt[_i]); }
          fprintf(stderr, "\n"); }
#endif
#ifdef STFS_DBG_IO_BANDS
        { extern unsigned long long g_stfs_dbg_fastwin_reads;
          fprintf(stderr, "[RDWIN] fastwin_reads=%llu\n", g_stfs_dbg_fastwin_reads); }
#endif
        { extern unsigned long long g_stfs_dbg_rr_calls, g_stfs_dbg_rr_bytes;
          fprintf(stderr, "[RDRR] reader_calls=%llu reader_bytes=%llu\n", g_stfs_dbg_rr_calls, g_stfs_dbg_rr_bytes); }
        fprintf(stderr, "[FAST] applied=%llu fallback=%llu map_blocks=%llu map_MiB=%llu\n",
                (unsigned long long)g_stfs_dbg_fast_applied,
                (unsigned long long)g_stfs_dbg_fast_fallback,
                (unsigned long long)g_stfs_dbg_map_blocks,
                (unsigned long long)(g_stfs_dbg_map_blocks * 4096ull / (1024ull * 1024ull)));
    }
    return use_exit(&v, ret);
}
