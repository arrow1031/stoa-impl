/*
 * d0_mkfs.c — 宿主侧**格式化入口**（`AC-D0.24` 的工具面：整盘 / 单分区两种模式）
 * ============================================================================
 * 归属：`stoa-impl/tools/`（共享工程工具，归底层/统筹）。**不是包交付面**。
 *
 * 它做什么（一句话）：把 `D0-卷与分区管理` 的**公开接口**装成一个可直接跑的格式化器——
 *
 *     整盘模式  --whole-disk  ：写分区表（MBR）→ 建分区 → 格式化该分区
 *     单分区模式 --partition  ：只格式化"已经存在的那个分区"（分区表由别人写）
 *
 * 纪律（与 `AC-D0.24` / `AC-D0.26` 一致，机器可核）：
 *   · 分区表**只经 `D0` 的公开接口**产出（`d0_mbr_add_partition` / `d0_mbr_generate` /
 *     `d0_mbr_parse` / `d0_disk_classify`）——本文件**不自己写**分区条目字节；
 *   · 分区类型字节**只从单一事实源取**（`stfs.h` 的 `STFS_MBR_TYPE_BYTE`），不写字面量；
 *   · 卷结构摆位**只经 `D0` 的 `d0_format_layout()` / `d0_format_volume()`**——
 *     本文件不内联任何"主/副总账、副引导表在哪"的推导；
 *   · 写入只发生在 `--image` 指向的**镜像文件**、或 `--disk N` **显式声明**的物理盘上
 *     （打开失败/判据不中即拒绝；物理盘的护栏见 `tools/stfs_physdisk.h`）。
 *
 * 物理盘（S2 追加，**加性**：`--image` 路径逐字节不变；2026-09-28 起**盘无关**）：
 *   `--disk N`   = 物理整盘模式。N 由操作者**显式**给出（**没有自动挑盘**），且必须配
 *                  `--expect-serial <SN>`（**序列号硬闸**：不一致即拒，退出码 4）。
 *                  判据全中（毒盘黑名单 / IsBoot / IsSystem / 盘号 / 序列号 / 容量下限 /
 *                  分区数 0）才动手；写前**魔数打点 + 读回比对**（`StFS-DISK0-PROBE`）。
 *   `--identify-only`  **零写核身**：只读打开、打印 Model/Serial/SizeGB/Parts/IsBoot/IsSystem，
 *                  **一个字节都不写**（不打魔数、不格式化）。`--expect-serial` 可选：
 *                  给了就按硬闸判（不一致 ⇒ 退出码 4），没给就是纯诊断。
 *   `--probe-only`   只做核身 + 魔数打点（**会写 1 个扇区**），不写分区表、不格式化。
 *   `--verify-only`  只读挂载校验：**不写任何字节**，按盘上真实 MBR 定位分区后读总账。
 *   `--selftest-image` / `--selftest-identity`   **自测专用**：介质用文件镜像、身份用注入值，
 *                  走的是**同一套判据与同一条格式化路径**（用于无提权时的等价验证）。
 *                  身份格式：`N|MODEL|SERIAL|SIZE_BYTES|PARTITIONS|ISBOOT|ISSYSTEM`
 *                  `|STFS_PARTS|PART_RANGES[|start:sectors]...`（后两段可省；
 *                  `PART_RANGES` = 分区范围**条数**，其后每段一条 `start:sectors`
 *                  ⇒ 让"范围式"护栏（`--range-only`）的正向判据在**离线**可验）。
 *
 * 本工具是**宿主程序**：允许 heap 与 printf；但它调用的库（D0/20/30/40/50）仍受
 * "零分配/零阻塞/零断言"约束，本工具不替它们开口子。
 *
 * 用法：
 *   d0_mkfs --whole-disk --image IMG [--start-lba 2048] [--count-sectors 262144]
 *           [--cluster 4096] [--label StFS] [--zero] [--verify]
 *   d0_mkfs --partition  --image IMG --start-lba 2048 [--count-sectors N] [...]
 *   d0_mkfs --partition  --table gpt --image IMG --start-lba A --count-sectors B [...]
 *           # 往**别人建的真 GPT 分区**里写（Windows 场景）：按 GPT 分区项定位，
 *           # 只写 [A, A+B)，不碰 LBA0..33 与备份区；A/B 必须与分区项**完全匹配**。
 *   d0_mkfs --disk N --identify-only [--expect-serial SN]                  # 零写核身
 *   d0_mkfs --whole-disk --disk N --expect-serial SN [--count-sectors N|0] [...]  # 物理盘
 *   d0_mkfs --whole-disk --disk N --expect-serial SN --probe-only          # 只核身+打点
 *   d0_mkfs --partition  --disk N --expect-serial SN --verify-only         # 只读挂载校验
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_format.h"
#include "d0_selfdesc.h"   /* v2 自述构造（历史；本版起格式化不再写它 —— 见 landing 文档） */
#include "stfs_volhead.h"  /* ★task-200：v3 卷头（校验/构造的唯一实现在包 20） */
#include "d0_format_marker.h"  /* 半格式化意图记录 + 补全动作的输入检查/计划（1a） */
#include "d0_part_table.h"
#include "d0_geometry.h"    /* d0_geometry_gpt_layout_bs()：4Kn 摆位/可用区的唯一推导点 */
#include "safepath.h"
#include "storage.h"
#include "meta.h"
#include "journal.h"        /* 50：根日志区头记录的**唯一**磁盘格式实现点（首建空日志区） */
#include "stfs_disk_layout.h"
#include "stfs_fixture.h"   /* stfs_fx_guid_to_bytes()：显示序转换的唯一实现点（共享设施） */
#include "stfs_physdisk.h"  /* 物理盘（按盘号）访问 + 真盘护栏（工具归属，见该头注释） */
#include "d0_mkfs_gpt_proof.h"    /* 写后自证：四段回读 + 拒绝分类（拆出的实现） */
#include "d0_mkfs_gpt_locate.h"   /* 按 GPT 定位已有分区（拆出的实现） */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__linux__)
/* 设备自述逻辑块大小探测（4Kn 修正）：只读 ioctl(BLKSSZGET)，不写任何字节。 */
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#endif

/*
 * 真盘护栏第二道防线（实现见 tools/stfs_physdisk.c；工具归属，不碰冻结包）：
 *   ① stfs_phys_view_selfcheck —— 视图内读回自证（偏移视图建成后、写前只读比对）；
 *   ② stfs_phys_parttable_sha256 —— 分区表保护区 LBA[0,34) 的 SHA-256 摘要（只读）。
 * 声明在此而不进头文件：本文件是它们的**唯一消费方**（不扩大公开面）。
 */
extern stfs_status_t stfs_phys_view_selfcheck(stfs_sp_device_t *base, stfs_sp_device_t *view,
                                              uint32_t timeout_ms);
extern stfs_status_t stfs_phys_parttable_sha256(stfs_sp_device_t *dev, uint32_t timeout_ms,
                                                uint8_t digest[32]);

/* ---------------------------------------------------------------- 默认参数 */

#define MK_DEFAULT_START_LBA   UINT64_C(2048)      /* 1 MiB 对齐（块 512/4096 都满足） */
#define MK_DEFAULT_COUNT       UINT64_C(262144)    /* 128 MiB（= vm 探针用的分区大小） */
#define MK_DEFAULT_CLUSTER     4096u
#define MK_BMP_SLOTS           8u

#define MK_ROOT_LOG_CLUSTER     2u
/* 2026-12-20（PROPOSAL §11.4 几何放大）：根日志区 2→8 簇（簇 2..9），条目区 1→4 簇
 *   （容量 264→~1080）；跨文件区顺延到簇 10（保留区上界 18 仍覆盖两者，40 的
 *   led_walk_reserved_end 取 max(root+2, cp+1, crossfile_start+crossfile_clusters) 不受影响）。 */
#define MK_ROOT_LOG_CLUSTERS    8u
#define MK_ROOT_ENTRY_CLUSTERS  4u
#define MK_CHECKPOINT_CLUSTER   1u
#define MK_CROSSFILE_START      10u
#define MK_CROSSFILE_CLUSTERS   8u

/* ---------------------------------------------------------------- 卷上下文 */

typedef struct mk_vol {
    /* 整文件设备（底层，归本工具所有） */
    stfs_sp_user_ctx_t   uctx;
    stfs_sp_device_t     base;

    /* 卷在设备内的定位：**换算与包装一律经包 20**（`stfs_sp_offset_attach`），
     * 本工具不自己加减 LBA ——"设备块大小 ↔ 512 B FS 扇区"的唯一所有者是包 20。 */
    stfs_sp_placement_t  placement;
    stfs_sp_offset_ctx_t octx;
    stfs_sp_device_t     dev;      /* 分区视角设备：LBA 0 = 分区起点 */
    stfs_handle_t        devh;     /* 分区视角句柄（包 20 的偏移包装） */
    stfs_handle_t        baseh;    /* 整文件设备句柄（写 LBA0 分区表用） */

    uint8_t  *st_scratch;
    uint8_t  *bmp_words;
    uint32_t  cluster_size;
    uint32_t  device_block_size;   /* 设备自述（镜像文件按 512 报） */
    uint64_t  part_start_lba;
    uint64_t  part_sectors;
    uint64_t  volume_sectors;      /* 卷容量 = 底层容量 − 起始扇区（包 20 给） */

    uint64_t  alloc_next;
    uint64_t  alloc_limit;

    /* 包 20 的安全路径**入口表本体**（`stfs_sp_get_safepath_v1` 填）。
     * 只读挂载（`--verify-only`）必须自备：写路径上它由 40 的 `ledger_format` 填好。 */
    stfs_safepath_v1_t  sp;

    stfs_meta_context_t mctx;
} mk_vol_t;

static stfs_status_t mk_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                       stfs_cluster_t *out_cluster)
{
    mk_vol_t *v = (mk_vol_t *)cookie;
    (void)purpose;
    if (v == NULL || out_cluster == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v->alloc_next + (uint64_t)count > v->alloc_limit) {
        return STFS_ERR_NO_SPACE;
    }
    *out_cluster = (stfs_cluster_t)v->alloc_next;
    v->alloc_next += (uint64_t)count;
    return STFS_OK;
}

/* 簇占用状态查询（同 `tools/stfs_image.c` 的口径）：bump 语义**精确推导**，越界报 INVALID_ARG。 */
static stfs_status_t mk_query_states(void *cookie, uint64_t first_cluster, uint32_t count,
                                     uint8_t *out_states)
{
    mk_vol_t *v = (mk_vol_t *)cookie;
    uint32_t i;

    if (v == NULL || out_states == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (first_cluster + (uint64_t)count > v->alloc_limit) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < count; i++) {
        out_states[i] = ((first_cluster + (uint64_t)i) < v->alloc_next) ? 2u : 0u;
    }
    return STFS_OK;
}

static stfs_status_t mk_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    (void)cookie;
    (void)cluster;
    (void)count;
    return STFS_OK;
}

static int64_t mk_now_ns(void *cookie)
{
    (void)cookie;
    static int64_t mk_now_ns_last = 0;
    int64_t t = (int64_t)time(NULL) * INT64_C(1000000000);
    if (t <= mk_now_ns_last) { t = mk_now_ns_last + INT64_C(1000000); }
    mk_now_ns_last = t;
    return t;
}

static void mk_release(mk_vol_t *v)
{
    free(v->st_scratch);
    free(v->bmp_words);
    /* 先卸偏移包装（它不动底层），再关底层句柄 —— 顺序与所有权一致。 */
    if (v->devh != 0u) {
        (void)stfs_sp_offset_detach(v->devh);
        v->devh = 0u;
    }
    if (v->baseh != 0u) {
        (void)stfs_sp_user_close(v->baseh);
        v->baseh = 0u;
    }
    memset(v, 0, sizeof(*v));
}

/**
 * 介质描述（**加性**：原来只有"镜像文件"一种介质，现在多出"物理盘"与"自测镜像"）。
 *
 * `is_phys` 是**唯一**分派点：
 *   · `is_phys != 0` ⇒ `stfs_phys_open()`（先只读核身、判据全中后才读写重开）；
 *   · `is_phys == 0` ⇒ 包 20 的 `stfs_sp_user_open()`（镜像文件 / 自测镜像）。
 * 两者产出的都是包 20 的 `stfs_sp_device_t` ⇒ 上层路径（D0/40/50）**一字不改**。
 */
typedef struct mk_medium {
    const char *tag;       /* 打印用："image" / "physdisk" / "selftest" */
    const char *path;      /* is_phys == 0 时的 UTF-8 路径 */
    uint32_t    disk_no;   /* is_phys != 0 时的物理盘号（**必须显式声明**，越界即拒） */
    int         is_phys;
    /* is_phys==0 时是否允许**设备/卷句柄**：uStfs provider 的合法入参就是卷（\\.\X:），
     * 必须放行；d0 命令行 --image 保持 0（设备命名空间一律拒）。 */
    int         allow_device;
} mk_medium_t;

/*
 * 设备自述逻辑块大小探测（**4Kn 修正**；本函数是"块大小从哪来"的**唯一**探测点）。
 *
 * 修前这是一句硬编码：`v->device_block_size = STFS_ST_SECTOR_BYTES;`（`d0_mkfs.c:239`）。
 * 后果（已在虚拟盘 4Kn 格上用**盘上字节**实测）：4Kn 介质上 GPT 主表头落在**字节 512**
 * ——那是硬件 LBA 0 内部（与保护性 MBR 同一个设备块），而不是规范要求的 LBA 1（字节 4096）；
 * 备份表头落在 `容量−512`（末块内部偏移 3584）而不是 `容量−4096`。
 *
 *   · POSIX 块设备（Linux 客户机的 /dev/nvme0n1、/dev/vdb…）：`ioctl(BLKSSZGET)` 实测；
 *   · 常规文件（镜像）：**如实**按 FS 扇区 512 报——文件没有"逻辑块"这一说，
 *     不假装知道更大的块大小（不猜，`AC-D0.17` 同源精神）；
 *   · 探测失败（非块设备 / 无权限 / 旧内核）：回落 512 = 修前的既有行为。
 *
 * 返回 0 = 探测不到 ⇒ 调用方按 512 处理。
 */
static uint32_t mk_probe_block_size(const char *path)
{
#if defined(__linux__)
    int fd;
    int bsz = 0;

    if (path == NULL) {
        return 0u;
    }
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0u;
    }
    if (ioctl(fd, BLKSSZGET, &bsz) != 0 || bsz < 512) {
        bsz = 0;                        /* 常规文件：没有逻辑块大小这一说 */
    }
    (void)close(fd);
    return (uint32_t)bsz;
#else
    (void)path;
    return 0u;                          /* 非 Linux 宿主：保持修前的 512（见上报局限） */
#endif
}

/**
 * 打开介质并填 `mk_vol_t` 的底层设备部分（容量 + 设备自述块大小）。
 *
 * 分区起始偏移的换算**归包 20**：`stfs_sp_offset_attach()` 把整设备包成
 * "LBA 0 = 分区起点"的卷设备，并把容量收缩为 `底层容量 − 起始扇区`。
 * 本工具只提供"偏移（字节）+ 设备自述块大小 + 簇大小"三件事，不做任何取整
 * （不合法就报错——这就是"绝不自动取整"的调用侧姿势）。
 */
static stfs_status_t mk_open_base(mk_vol_t *v, const mk_medium_t *m)
{
    stfs_status_t rc;

    if (m->is_phys != 0) {
        rc = stfs_phys_open(m->disk_no, &v->uctx, &v->base, &v->baseh);
    } else {
        rc = stfs_sp_user_open(m->path, &v->uctx, &v->base, &v->baseh);
        if (rc == STFS_OK && m->allow_device == 0 &&
            stfs_sp_user_handle_is_device(v->uctx.os_handle) != 0) {
            (void)stfs_sp_user_close(v->baseh);
            fprintf(stderr, "已拒绝：句柄最终路径是卷/设备而非普通文件（判据来源=handle-volume）\n");
            return STFS_ERR_INVALID_ARG;
        }
    }
    if (rc != STFS_OK) {
        if (m->is_phys != 0) {
            fprintf(stderr, "打开物理盘失败（%d）：PhysicalDrive%u（需提权；绝不降级为别的介质）\n",
                    (int)rc, (unsigned)m->disk_no);
        } else {
            fprintf(stderr, "打开镜像失败（%d）：%s（只写镜像文件，绝不碰物理盘/真实卷）\n",
                    (int)rc, m->path);
        }
        return rc;
    }
    if (v->base.capacity_sectors == NULL) {
        fprintf(stderr, "介质容量未知（不是常规文件也不是可探容量的设备？）：%s\n", m->tag);
        return STFS_ERR_INVALID_ARG;
    }
    /* 设备自述块大小：**实测**（修前是硬编码 `STFS_ST_SECTOR_BYTES` ⇒ 4Kn 介质上
     * GPT 落在字节 512，见 mk_probe_block_size 的注释）。
     * `is_phys != 0` 走 Windows 物理盘（无 POSIX ioctl）⇒ 如实回落 512 并标注，
     * **不假装知道** 4Kn；该局限见上报。 */
    v->device_block_size = STFS_ST_SECTOR_BYTES;
    if (m->is_phys == 0) {
        uint32_t probed = mk_probe_block_size(m->path);
        if (probed >= STFS_ST_SECTOR_BYTES) {
            v->device_block_size = probed;
        }
    }
    printf("medium: tag=%s 设备自述逻辑块大小=%u B%s\n", m->tag,
           (unsigned)v->device_block_size,
           (v->device_block_size > STFS_ST_SECTOR_BYTES)
               ? "（★ 实测 >512 ⇒ GPT 摆位按设备块表达）"
               : ((m->is_phys != 0) ? "（物理盘路径：非 Linux 宿主未探询 ⇒ 按 512 报）"
                                    : "（实测/常规文件如实报 512）"));
    return STFS_OK;
}

/** 在底层设备之上装配"分区视角"偏移包装（起始偏移/簇大小全部经包 20 的判据）。 */
static stfs_status_t mk_attach_offset(mk_vol_t *v, uint64_t start_lba, uint64_t count)
{
    stfs_status_t rc;

    memset(&v->placement, 0, sizeof(v->placement));
    v->placement.struct_size = (uint32_t)sizeof(v->placement);
    v->placement.device_block_size = v->device_block_size;
    v->placement.start_byte_offset = start_lba * (uint64_t)STFS_ST_SECTOR_BYTES;
    v->placement.cluster_size = v->cluster_size;

    rc = stfs_sp_placement_check(&v->placement);
    if (rc != STFS_OK) {
        fprintf(stderr, "卷定位不合法（%d）：start_byte_offset=%llu block=%u cluster=%u"
                        "（包 20 的判据：**绝不自动取整**）\n",
                (int)rc, (unsigned long long)v->placement.start_byte_offset,
                (unsigned)v->placement.device_block_size, (unsigned)v->cluster_size);
        return rc;
    }
    rc = stfs_sp_offset_attach(&v->base, &v->placement, &v->octx, &v->dev, &v->devh);
    if (rc != STFS_OK) {
        fprintf(stderr, "按偏移打开失败（%d）\n", (int)rc);
        return rc;
    }
    v->part_start_lba = start_lba;
    v->part_sectors = count;
    v->volume_sectors = v->octx.capacity_sectors;
    if (v->volume_sectors == 0u || v->volume_sectors > count) {
        v->volume_sectors = count;      /* 底层无容量探测时按调用方声明的分区大小 */
    }
    return STFS_OK;
}

/** 40 层用的簇工作区与位图缓存（宿主提供内存；包 40 零动态分配）。 */
static stfs_status_t mk_alloc_scratch(mk_vol_t *v)
{
    v->st_scratch = (uint8_t *)malloc(v->cluster_size);
    v->bmp_words = (uint8_t *)malloc((size_t)MK_BMP_SLOTS *
                                     STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    if (v->st_scratch == NULL || v->bmp_words == NULL) {
        fprintf(stderr, "宿主内存不足\n");
        return STFS_ERR_NO_SPACE;
    }
    v->alloc_next = 1u;
    v->alloc_limit = v->part_sectors / (v->cluster_size / STFS_ST_SECTOR_BYTES);
    return STFS_OK;
}

/** 装配"整介质 + 卷定位 + 宿主工作区"（三种介质走同一条路 ⇒ 行为一致）。 */
static stfs_status_t mk_open(mk_vol_t *v, const mk_medium_t *m, uint64_t start_lba,
                             uint64_t count, uint32_t cluster_size)
{
    stfs_status_t rc;

    memset(v, 0, sizeof(*v));
    v->cluster_size = cluster_size;

    rc = mk_open_base(v, m);
    if (rc != STFS_OK) {
        mk_release(v);
        return rc;
    }
    rc = mk_attach_offset(v, start_lba, count);
    if (rc != STFS_OK) {
        mk_release(v);
        return rc;
    }
    rc = mk_alloc_scratch(v);
    if (rc != STFS_OK) {
        mk_release(v);
        return rc;
    }
    return STFS_OK;
}

/* ★2026-12-14 明确记录（**本文件改不了**的一条，别重复排查）：
 *   `mk_bind_meta` 里给 40 的 `storage.safe.io_timeout_ms` 无论写什么都会被**包 30 覆盖**——
 *   `30-存储抽象层/storage.c` 的 `stfs_st_open()` 直接 `ctx->safe.io_timeout_ms =
 *   STFS_SAFEPATH_IO_TIMEOUT_MS`（100 ms）；D0 的 `d0_format.c` 也有几处直接用该常量。
 *   后果（实测）：`--whole-disk --image --no-mbr` 在**新建稀疏**镜像上必然 `D0 rc=-3`
 *   （`格式化失败：D0 rc=-3（40 层 rc=-3）`）；同一镜像把格式化要写的几段先写一遍（=已分配）
 *   就 OK（预触区：LBA 0..2048 / 65536 / 131072 / 1049088 各 1.5K 扇区）。
 *   ⇒ 修点在 30/40 的预算归属，不属于 tools 目录与 D0 公开面，**本单不改**；
 *     支持矩阵里如实标"不支持（预算归属 30/40）"。 */

/** 装配 40 的上下文（簇工作区/位图缓存/PARTITION_SECTORS 都按本分区给）。 */
static void mk_bind_meta(mk_vol_t *v)
{
    mk_vol_t *self = v;

    memset(&v->mctx, 0, sizeof(v->mctx));
    v->mctx.struct_size = (uint32_t)sizeof(v->mctx);
    v->mctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->mctx.storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    v->mctx.storage.safe.device = (stfs_handle_t)(uintptr_t)&v->dev;
    v->mctx.storage.safe.cluster_size = v->cluster_size;
    v->mctx.storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    v->mctx.storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    v->mctx.storage.cluster_scratch = v->st_scratch;
    v->mctx.storage.cluster_scratch_bytes = v->cluster_size;
    v->mctx.storage.cache_memory = v->bmp_words;
    v->mctx.storage.cache_slots = MK_BMP_SLOTS;
    v->mctx.storage.cache_bytes = (uint32_t)((uint64_t)MK_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->mctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->mctx.storage.geometry.cluster_size = v->cluster_size;
    v->mctx.storage.partition_sectors = v->part_sectors;
    v->mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    v->mctx.host.cookie = self;
    v->mctx.host.alloc_clusters = mk_alloc_clusters;
    v->mctx.host.free_clusters = mk_free_clusters;
    v->mctx.host.query_states = mk_query_states;
    v->mctx.host.now_ns = mk_now_ns;
    v->mctx.host.space_used = NULL;
}

/* ---------------------------------------------------------------- 小工具 */

static void mk_usage(void)
{
    printf("d0_mkfs — D0 格式化入口（工具面）\n"
           "用法：\n"
           "  d0_mkfs --whole-disk --image IMG [选项]   写分区表 + 建分区 + 格式化\n"
           "  d0_mkfs --partition  --image IMG --start-lba N [--count-sectors N] [选项]\n"
           "  d0_mkfs --disk N --identify-only [--expect-serial SN]   **零写**核身打印\n"
           "  d0_mkfs --whole-disk --disk N --expect-serial SN [选项]  **物理盘**（需提权）\n"
           "  d0_mkfs --whole-disk --disk N --expect-serial SN --probe-only  核身 + 魔数打点读回\n"
           "  d0_mkfs --partition  --disk N --expect-serial SN --verify-only 只读挂载校验（零写）\n"
           "  d0_mkfs --partition  --image IMG --resume [--dry-run]  半格式化补全（1a）\n"
           "      补全按 LBA 3/7 的意图记录进行；--dry-run 只判定、零写（补全的负对照）\n"
           "      退出码：0=到目标态 1=算不出/写了没落 5=BLOCKED（写保护/在用）6=旧档\n"
           "介质（二选一）：\n"
           "  --image IMG          镜像文件（原有路径，行为不变）\n"
           "  --disk N             物理盘整盘（N 由操作者**显式**给出；**没有自动挑盘**，越界即拒）\n"
           "身份硬闸（**--disk N 必填**；--identify-only 可选）：\n"
           "  --expect-serial SN   期望序列号：与设备实测 Serial **不一致即拒**（退出码 4）\n"
           "  --expect-model  MO   期望型号：与实测 model **逐字节比对**，不一致即拒（写入路径必填）\n"
           "破坏性双确认（写入路径必填；--identify-only / --verify-only / --selftest-image 不需要）：\n"
           "  STFS_DESTRUCTIVE_OK=1            环境变量（前一半）\n"
           "  --i-know-this-erases-the-disk    命令行旗标（后一半）\n"
           "  --allow-stfs-partition  **opt-in**：判据⑥ 放宽为\"盘上只有合法 StFS MBR 分区\"\n"
           "                       （默认关。**格式化后的盘必须给这一项**，否则 verify-only /\n"
           "                       identify-only 会被自己的护栏拒；混合盘/非 StFS 类型仍拒）\n"
           "选项：\n"
           "  --table mbr|gpt      分区表种类（默认 mbr ⇒ 行为与既有逐字相同）\n"
           "                       MBR 侧类型 0x7F：**0x7F + v3 卷头**可用于 Windows/Linux；旧 v2 卷\n"
           "                       不得以 0x7F 暴露给 Windows（R-05 起驱动只认 v3 卷头 STFSHEAD）\n"
           "                        **--partition --table gpt**：按 GPT 分区项定位（LBA1 签名/表头 CRC/条目\n"
           "                        CRC/主备一致/完全匹配/可用区 全 fail-closed），要求显式 --start-lba\n"
           "                        与 --count-sectors；只写 [start, start+count)，不碰 LBA0..34 与备份区\n"
           "  --gpt-type basic|stfs  --table gpt 分区类型 GUID（默认 **basic**）：\n"
           "                       basic=Microsoft 基本数据（EBD0A0A2-B9E5-4433-87C0-68B6B72699C7，\n"
           "                       生产默认：Windows 当普通数据分区读/问）；stfs=显式 legacy 私有\n"
           "                       StFS GUID（13073c46-…，仅兼容/测试）。StFS 标识放 GPT 分区名\n"
           "                       (StFS:<label>) 与分区唯一 GUID（stfs-gpt-partition 命名空间）。\n"
           "  --no-mbr             **superfloppy**：整盘即卷、不写分区表（需 --whole-disk +\n"
           "                       显式 --count-sectors，隐含 --start-lba 0）。给真实 Windows 用：\n"
           "                       自定义 MBR 类型 0x7F 不会被自动认领成卷，无分区表才会分盘符\n"
           "  --start-lba N        分区起始 LBA（默认 %llu）\n"
           "  --count-sectors N    分区扇区数（默认 %llu；显式给 0 = 用满剩余；\n"
           "                       --table gpt 时=用满 GPT 可用区 [first_usable,last_usable]）\n"
           "  --cluster N          簇大小（默认 %u）\n"
           "  --label S            卷标（默认 StFS-VOL）\n"
           "  --zero               先把整个分区清零（默认只写该写的）\n"
           "  --verify             格式化后回读总账/引导表并打印（默认开）\n"
           "  --no-verify          跳过回读\n"
           "  --no-discard         格式化前**不发** discard/TRIM（默认：设备报 TrimEnabled 时\n"
           "                       对即将覆盖的那一段发一次；不支持则空操作，格式化照常）\n"
           "  --identify-only      **零写**：只读打开、只打印身份（Model/Serial/SizeGB/Parts/IsBoot/IsSystem）\n"
           "  --verify-only        只读：定位盘上的 StFS 分区并读总账（需 --partition；零写）\n"
           "  --probe-only         只做核身 + 魔数打点读回（**会写 1 个扇区**；不写分区表/不格式化）\n"
           "写判据（2026-12-14 起，对 --image / --disk 一致）：\n"
           "  每个落盘写都**回读自证** —— 驱动报 rc/done 不算数，盘上字节逐字节相等才放行；\n"
           "  不等则**预算加倍重试**（至多 3 次），仍不等才拒。STFS_MKFS_IO_TIMEOUT_MS 设的是\n"
           "  **每次尝试**的预算（默认 5000 ms），不是总预算；慢介质可加大，但判据不变。\n"
           "自测（**无提权时的等价验证**；介质仍是文件镜像，绝不打开物理设备）：\n"
           "  --selftest-image IMG          介质 = 文件镜像（需与 --disk 同用）\n"
           "  --selftest-identity \"N|MODEL|SERIAL|SIZE_BYTES|PARTITIONS|ISBOOT|ISSYSTEM"
           "|STFS_PARTS|PART_RANGES[|start:sectors]...\"\n"
           "                                注入身份（空字段=未知；末几段可省；"
           "STFS_PARTS=来源②认出的 StFS 类型分区项数；"
           "PART_RANGES=分区范围条数，其后每段一条 `start:sectors`，"
           "供 --range-only 的**范围式护栏**离线验证）\n",
           (unsigned long long)MK_DEFAULT_START_LBA,
           (unsigned long long)MK_DEFAULT_COUNT, (unsigned)MK_DEFAULT_CLUSTER);
}

static uint64_t mk_parse_u64(const char *s)
{
    return (uint64_t)strtoull(s, NULL, 10);
}

/** 确定性 UUID（本工具不做"真随机"：可复现优先；A0/L3 才需要真随机源）。 */
static void mk_uuid_of(uint8_t out[16], const char *label, uint64_t count)
{
    uint64_t seed = (uint64_t)count ^ UINT64_C(0x9E3779B97F4A7C15);
    uint32_t i;

    for (i = 0u; label[i] != '\0'; ++i) {
        seed ^= (uint64_t)(uint8_t)label[i];
        seed *= UINT64_C(0x100000001B3);
    }
    for (i = 0u; i < 16u; ++i) {
        out[i] = (uint8_t)((seed >> ((uint64_t)(i % 8u) * 8u)) & UINT64_C(0xFF));
        seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
    }
    out[6] = (uint8_t)((out[6] & 0x0Fu) | 0x40u);   /* RFC 4122 v4（形态正确） */
    out[8] = (uint8_t)((out[8] & 0x3Fu) | 0x80u);
}

/*
 * MBR 磁盘签名（偏移 0x1B8，4 字节，**必须非 0**）。
 *
 * 为什么必须非 0：全 0 签名是"未初始化盘"的标记——实测（任务 g1）7-Zip 因此
 * 拒收镜像（"Can not open the file as [MBR] archive"），Windows 也不为该盘
 * 出示分区（Get-Partition 找不到对象）。
 *
 * 取值**确定性**：由（start, count, disk_sectors）经 FNV-1a 推出——同参数同签名，
 * 净盘/脏盘两条路径（--image / --disk，含 --selftest-image）产物**逐字节一致**；
 * 不引入随机源（无"有意随机项"）。FNV-1a 撞 0 时兜底为非 0 常量。
 */
static uint32_t mk_disk_signature(uint64_t start, uint64_t count, uint64_t disk_sectors)
{
    uint32_t h = 2166136261u;   /* FNV-1a offset basis */
    uint64_t words[3];
    uint32_t i, k;

    words[0] = start;
    words[1] = count;
    words[2] = disk_sectors;
    for (i = 0u; i < 3u; ++i) {
        for (k = 0u; k < 8u; ++k) {
            h ^= (uint32_t)((words[i] >> (k * 8u)) & 0xFFu);
            h *= 16777619u;     /* FNV prime */
        }
    }
    if (h == 0u) {
        h = 0x53544653u;        /* "STFS" 兜底：磁盘签名**必须非 0** */
    }
    return h;
}

/*
 * LBA → CHS（MBR 分区项的 CHS_start / CHS_end，3 字节惯例编码）。
 *
 * 几何取**真盘惯例** 255 头 / 63 扇区——与两条既有事实一致：
 *   ① 本工具写出的分区自述 VBR 按同一惯例报 SPT=63 / HEADS=255（d0_selfdesc）；
 *   ② 真机实测（DiskGenius 读真盘）：start_lba=2048 ⇒ CHS 0/32/33，
 *      与该几何下的换算逐位相符。
 * LBA 超出 CHS 可表达域（≥ 1024·255·63）时按惯例写最大 CHS（FE FF FF，
 * 与 Windows/Linux 工具链一致）；LBA 字段本身才是权威，CHS 只是兼容性摆设，
 * 但必须**非 0 且合法**——全 0 CHS 会让严格工具（7-Zip/Windows）拒收整张 MBR。
 */
static void mk_lba_to_chs(uint64_t lba, uint8_t out[3])
{
    const uint64_t max_lba = UINT64_C(1024) * 255u * 63u;   /* CHS 可表达上限 */
    uint64_t cyl;
    uint32_t head, sec;

    if (lba >= max_lba) {
        out[0] = 0xFEu;
        out[1] = 0xFFu;
        out[2] = 0xFFu;
        return;
    }
    cyl = lba / (255u * 63u);
    head = (uint32_t)((lba / 63u) % 255u);
    sec = (uint32_t)(lba % 63u) + 1u;                       /* 扇区号 1 起 */
    out[0] = (uint8_t)head;
    out[1] = (uint8_t)(sec | ((uint32_t)(cyl >> 2u) & 0xC0u));
    out[2] = (uint8_t)(cyl & 0xFFu);
}

/* ---------------------------------------------------------------- 两种模式 */

/** 把 UTF-8 字符串按码点解码为 UTF-16 码元追加到 out（cap 含末尾 NUL 槽）。
 *  非法序列/孤立代理 ⇒ U+FFFD；代理对完整写入；截断不拆代理对；返回新长度（码元数）。 */
static size_t mk_utf16_put(const char *src, uint16_t *out, size_t cap, size_t pos)
{
    const unsigned char *p = (const unsigned char *)src;

    if (src == NULL || out == NULL || cap == 0u) { return pos; }
    while (*p != 0u && pos + 1u < cap) {
        uint32_t cp;
        size_t len;

        if (*p < 0x80u) {
            cp = (uint32_t)*p; len = 1u;
        } else if ((*p & 0xE0u) == 0xC0u && p[1] != 0u) {
            cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
            len = 2u;
            if (cp < 0x80u) { cp = 0xFFFDu; }
        } else if ((*p & 0xF0u) == 0xE0u && p[1] != 0u && p[2] != 0u) {
            cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
            len = 3u;
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) { cp = 0xFFFDu; }
        } else if ((*p & 0xF8u) == 0xF0u && p[1] != 0u && p[2] != 0u && p[3] != 0u) {
            cp = ((uint32_t)(p[0] & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) |
                 ((uint32_t)(p[2] & 0x3Fu) << 6) | (uint32_t)(p[3] & 0x3Fu);
            len = 4u;
            if (cp < 0x10000u || cp > 0x10FFFFu) { cp = 0xFFFDu; }
        } else {
            cp = 0xFFFDu; len = 1u;
        }
        p += len;
        if (cp < 0x10000u) {
            out[pos++] = (uint16_t)cp;
        } else {
            uint32_t v = cp - 0x10000u;
            if (pos + 2u >= cap) { break; }   /* 放不下完整代理对 ⇒ 不拆对，停止 */
            out[pos++] = (uint16_t)(0xD800u + (v >> 10));
            out[pos++] = (uint16_t)(0xDC00u + (v & 0x3FFu));
        }
    }
    return pos;
}

/** GPT 分区类型 GUID 的**唯一**取用点（落盘与打印共用，防止两者不一致）。
 *  默认 = Microsoft 基本数据（Windows 当普通数据分区读/问；StFS 标识放分区名/唯一 GUID）；
 *  legacy_stfs != 0 时 = stfs.h 的自定义 StFS GUID（仅显式 --gpt-type stfs 兼容用）。
 *  注意：卷内属性 fs_type_guid / 格式请求仍用 STFS_GPT_TYPE_GUID，不随 GPT 分区类型改。 */
static const char *mk_gpt_type_guid_str(int legacy_stfs)
{
    return (legacy_stfs != 0) ? STFS_GPT_TYPE_GUID : "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7";
}

/** `--whole-disk --table gpt`：用 D0 的公开接口写纯 GPT（保护性 MBR + 主/备 GPT）。
 * 落盘位置全部取自 d0_gpt_generate() 回填的 LBA（本文件不重写摆位公式、不自己拼字节）。 */
/* ★负对照（默认关）：D0_SIM_LAST_UNREADABLE=1 时，把“自报最后一块”模拟成不可读一次
 *   ⇒ 验证末扇区探测/收缩/证据打印这条路径真的执行（不依赖某块 U 盘的幻影扇区）。 */
static int mk_sim_last_unreadable(void)
{
    const char *e = getenv("D0_SIM_LAST_UNREADABLE");
    return (e != NULL && e[0] == '1') ? 1 : 0;
}

/* ★2026-12-09：宿主格式化工具的 I/O 预算**不复用**运行期常量。
 *   STFS_SAFEPATH_IO_TIMEOUT_MS（100 ms）是内核零阻塞契约（verify_layout.c 有断言锁死），
 *   拿它去写 16 KiB 的 GPT 备份条目数组是把两套语义混用：实测 done=32/32 却返回
 *   STFS_ERR_TIMEOUT ⇒ 整条格式化被拒（现场表现为「写备份 GPT 条目数组失败」）。
 *   工具给自己一套预算：默认 5000 ms，可用 STFS_MKFS_IO_TIMEOUT_MS 覆盖（慢介质可调）。
 *   注意：**不改** STFS_SAFEPATH_IO_TIMEOUT_MS —— 那是运行期护栏。
 *
 * ★2026-12-14（补缺：镜像路径上 --table gpt **从未真正跑通**）：上面那句"5000 ms 够用"
 *   **不成立**。本机实测（F:/C: 两个卷，且用**绕开本项目全部代码**的裸 Win32 WriteFile
 *   复测，读数一致）：对 **新建 1 GiB 稀疏镜像** 的尾部未分配区间写 16 KiB，
 *   单次 WriteFile 要 **5–14 s**。于是同一条 --whole-disk --image --table gpt 命令
 *   能拿到两种读数：done=0/32（取消发生在落盘之前）/ done=32/32（数据已落、完成通知晚到），
 *   两者都被旧实现当"失败"拒掉 ⇒ 格式化整条被拒、镜像上没有 GPT。
 *   ⇒ 结论：**wall-clock 预算不能当完整性判据**。判据只能是"回读"（本仓纪律：不信自报，
 *     实测）；预算现在只是"每次尝试等多久"，首版 5000 ms，失败按 2 倍自适应（有界）。
 *     详见 mk_write_exact()。 */
#define D0_MKFS_IO_TIMEOUT_DEFAULT_MS 5000u

static uint32_t mk_io_timeout_ms(void)
{
    static uint32_t cached = 0u;
    if (cached == 0u) {
        const char *e = getenv("STFS_MKFS_IO_TIMEOUT_MS");
        long v = (e != NULL) ? strtol(e, NULL, 10) : 0;
        cached = (v > 0 && v <= 600000) ? (uint32_t)v : D0_MKFS_IO_TIMEOUT_DEFAULT_MS;
    }
    return cached;
}

/* ★B：**一个返回码不许背两个语义**（2026-12-01 同类教训：0xC000014F 同时表示「不是 STFS」
 *   与「账本坏」）。下面把两种「慢」分开描述，并给出**唯一的判据**。
 *
 * ★2026-12-14 重写（补缺，不是放宽风控）：旧实现把「单次 IO 的 wall-clock 预算」当成
 *   完整性判据，于是同一条命令的两种读数都被拒：
 *     done == n  ⇒ 数据已全部写入，只是完成通知晚到（旧实现报「已写满但被判失败」）；
 *     done == 0  ⇒ 取消发生在落盘之前（旧实现报「部分写/失败」）。
 *   实测（--whole-disk --image vol1g.raw --table gpt，新建 1 GiB 镜像）：两种读数都出现过；
 *   同一个 16 KiB 写若给足预算（60 s）就是 rc=0，裸 Win32 WriteFile 对照同样要 5–14 s。
 *   ⇒ 慢是宿主的现实，不是驱动的失败。**判据只能是回读**（本仓纪律：不信自报，实测）：
 *   ① rc==OK && done==n ⇒ 干净成功（不进回读 ⇒ 健康机器上的输出与改前逐字一致）；
 *   ② 否则回读同区间逐字节比对：
 *        一致 ⇒ 数据确已落盘 ⇒ 放行，并把 rc/done/timed_out/预算打出来（让「慢」可见）；
 *        不一致 ⇒ 预算**加倍**后再试（绝对偏移写、内容幂等），至多 MK_WRITE_ATTEMPTS 次；
 *   ③ 全不成 ⇒ 如实拒（lba/扇区数/次数），返回码仍是最后一次的真实 rc。
 *   这不是放大上限：真失败的判据没有被放宽，反而从「驱动自报」升级成「盘上回读」。 */
/* 写失败重试次数与预算上限：定义在 d0_mkfs_gpt_proof.h（与写后自证共用同一组值）。 */

/** [lba, lba+n) 回读并与 buf 逐字节比对：1 = 逐字节一致（**已自证落盘**），0 = 不一致或读不回来。
 *  只据「读到的东西」下结论：读不回来时返回 0（= 没有证据），由调用方决定重试还是拒。 */
static int mk_readback_matches(stfs_sp_device_t *dev, uint64_t lba, uint32_t n,
                               const uint8_t *buf, uint32_t budget_ms)
{
    uint8_t chunk[STFS_ST_SECTOR_BYTES * 128u];   /* 64 KiB：一次 128 个 512 B 扇区 */
    uint32_t off = 0u;

    while (off < n) {
        uint32_t take = (n - off > 128u) ? 128u : (n - off);
        uint32_t done = 0u, timed_out = 0u;
        stfs_status_t rc = dev->read_sectors(dev, lba + (uint64_t)off, take, chunk,
                                             budget_ms, &done, &timed_out);
        if (rc != STFS_OK || done != take || timed_out != 0u) {
            return 0;   /* 读不回来 ⇒ 不能自证（不是「错」，是「没有证据」） */
        }
        if (memcmp(chunk, buf + (size_t)off * (size_t)STFS_ST_SECTOR_BYTES,
                   (size_t)take * (size_t)STFS_ST_SECTOR_BYTES) != 0) {
            return 0;
        }
        off += take;
    }
    return 1;
}

/** 绝对偏移写 + **回读自证** + 有界自适应预算（唯一写原语；本文件所有落盘都走它）。 */
static stfs_status_t mk_write_exact(stfs_sp_device_t *dev, uint64_t lba, uint32_t n,
                                    const uint8_t *buf, const char *what)
{
    uint32_t budget = mk_io_timeout_ms();
    uint32_t attempt;
    stfs_status_t last_rc = STFS_ERR_CORRUPT;

    for (attempt = 0u; attempt < MK_WRITE_ATTEMPTS; attempt++) {
        uint32_t done = 0u, timed_out = 0u;
        stfs_status_t rc = dev->write_sectors(dev, lba, n, buf, budget, &done, &timed_out);

        last_rc = rc;
        if (rc == STFS_OK && done == n) {
            if (attempt != 0u) {
                printf("%s：第 %u 次尝试干净完成（设备 LBA %llu，%u 扇区，预算 %u ms）\n",
                       what, (unsigned)(attempt + 1u), (unsigned long long)lba,
                       (unsigned)n, (unsigned)budget);
            }
            return STFS_OK;
        }
        /* 驱动说失败不等于没写下去；说「已写满」也不等于整段都对 —— 一律回读判。 */
        if (mk_readback_matches(dev, lba, n, buf, budget) != 0) {
            printf("%s：驱动报 rc=%d done=%u/%u timed_out=%u（预算 %u ms，设备 LBA %llu）"
                   "，但**回读逐字节一致** ⇒ 数据确已落盘，按成功放行（第 %u 次尝试）\n",
                   what, (int)rc, (unsigned)done, (unsigned)n, (unsigned)timed_out,
                   (unsigned)budget, (unsigned long long)lba, (unsigned)(attempt + 1u));
            return STFS_OK;
        }
        if (attempt + 1u >= MK_WRITE_ATTEMPTS) {
            break;
        }
        if (budget < MK_WRITE_BUDGET_MAX_MS) {
            budget = (budget > MK_WRITE_BUDGET_MAX_MS / 2u) ? MK_WRITE_BUDGET_MAX_MS
                                                           : budget * 2u;
        }
        fprintf(stderr, "%s：rc=%d done=%u/%u timed_out=%u 且**回读不一致**（设备 LBA %llu，"
                        "%u 扇区）⇒ 数据没落下；预算加放到 %u ms 重试（第 %u/%u 次）\n",
                what, (int)rc, (unsigned)done, (unsigned)n, (unsigned)timed_out,
                (unsigned long long)lba, (unsigned)n, (unsigned)budget,
                (unsigned)(attempt + 2u), (unsigned)MK_WRITE_ATTEMPTS);
    }
    fprintf(stderr, "%s：**%u 次尝试后仍无落盘证据**（设备 LBA %llu，%u 扇区，"
                    "最后一次 rc=%d）⇒ 拒（不猜、不降级、不跳过）\n",
            what, (unsigned)MK_WRITE_ATTEMPTS, (unsigned long long)lba, (unsigned)n,
            (int)last_rc);
    return (last_rc != STFS_OK) ? last_rc : STFS_ERR_CORRUPT;
}

static stfs_status_t mk_write_gpt(mk_vol_t *v, uint64_t start, uint64_t count,
                                  uint64_t disk_sectors, const char *label, int legacy_stfs)
{
    d0_mbr_table_t pmbr;
    d0_partition_t p;
    d0_gpt_geom_t geom;
    d0_gpt_table_t t;
    d0_gpt_layout_t lay;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint8_t blk[MK_MAX_DEVICE_BLOCK];   /* 一个**完整设备块**（表头/PMBR 零填充写） */
    uint8_t rblk[MK_MAX_DEVICE_BLOCK];  /* 末扇区探测/备份表头回读 */
    uint64_t total_reported;            /* 设备 ioctl 自报的设备 LBA 数（不轻信） */
    uint8_t type_guid[D0_GUID_BYTES];
    uint32_t slot = 0u;
    uint32_t sectors;
    uint32_t done = 0u, timed_out = 0u;
    uint32_t i;
    uint32_t mul;                       /* 设备块/512：设备 LBA → 512 B FS 扇区的比 */
    uint64_t total_dev;                 /* 盘总**设备 LBA** 数 */
    stfs_status_t rc;

    /* (0) 设备块大小：**实测值**（修前此处不存在，GPT 一律按 512 摆位 ⇒ 4Kn 落在字节 512）。
     * 判据与包 20 的 placement 检查同源：≥512、是 2 的幂、且 ≤ 本工具缓冲上限。 */
    if (v->device_block_size < STFS_ST_SECTOR_BYTES ||
        v->device_block_size > MK_MAX_DEVICE_BLOCK ||
        (v->device_block_size & (v->device_block_size - 1u)) != 0u) {
        fprintf(stderr, "设备块大小不可用（%u B）：要求 512 ≤ 块 ≤ %u 且为 2 的幂 ⇒ 拒\n",
                (unsigned)v->device_block_size, (unsigned)MK_MAX_DEVICE_BLOCK);
        return STFS_ERR_INVALID_ARG;
    }
    mul = v->device_block_size / (uint32_t)STFS_ST_SECTOR_BYTES;
    /* 容量必须整除设备块（否则最后半个块不属于本盘）⇒ 如实拒，**不截断**。 */
    if ((disk_sectors % (uint64_t)mul) != 0u) {
        fprintf(stderr, "介质容量 %llu×512 B 不是设备块 %u B 的整数倍 ⇒ 拒（不截断）\n",
                (unsigned long long)disk_sectors, (unsigned)v->device_block_size);
        return STFS_ERR_INVALID_ARG;
    }
    /* 分区范围必须落在**设备块边界**上：不成块 ⇒ 明确拒（**绝不自动取整**：取整后
     * 表头里的 FirstLBA/LastLBA 与真正格式化的字节位置会不一致）。 */
    if ((start % (uint64_t)mul) != 0u || (count % (uint64_t)mul) != 0u) {
        fprintf(stderr, "分区范围 start=%llu count=%llu（512 B 单位）不是设备块 %u B 的整数倍"
                        " ⇒ 拒（绝不自动取整）\n",
                (unsigned long long)start, (unsigned long long)count,
                (unsigned)v->device_block_size);
        return STFS_ERR_ALIGN_INVALID;
    }
    total_dev = disk_sectors / (uint64_t)mul;
    total_reported = total_dev;

    /* (0b) ★真机缺陷（GPT 幻影末扇区）：设备常把最后 1 个 LBA 报成可用但实际读不到；
     *   GPT 备份表头正好落在那里 ⇒ 工具报 OK 但备份不存在。
     *   纪律：不信自报，**实测**最后一块可读；不可读就按实测边界收缩，并如实打印两个值。 */
    {
        uint32_t shrink = 0u;
        uint32_t probe_retries = 0u;
        while (shrink < 64u) {
            uint32_t attempt;
            uint32_t ok = 0u;

            /* ★重试 3 次再收缩：单次 100ms 超时不该让容量静默少一块（复核发现）。 */
            for (attempt = 0u; attempt < 3u; attempt++) {
                uint64_t last = total_dev - 1u;

                if (mk_sim_last_unreadable() != 0 && shrink == 0u) {
                    rc = STFS_ERR_CORRUPT;   /* 负对照：该块持续不可读（模拟真坏块） */
                } else {
                    done = 0u;
                    timed_out = 0u;
                    rc = v->base.read_sectors(&v->base, last * (uint64_t)mul, mul, rblk,
                                              mk_io_timeout_ms(), &done, &timed_out);
                }
                if (rc == STFS_OK && done == mul && timed_out == 0u) { ok = 1u; break; }
                probe_retries++;
            }
            if (ok != 0u) { break; }
            total_dev--;               /* 重试 3 次仍不可读 ⇒ 收缩一个设备块 */
            shrink++;
        }
        if (total_dev < 34u) {
            fprintf(stderr, "末扇区探测失败：连续收缩 %u 块后仍不可读 ⇒ 拒（不猜几何）\n", shrink);
            return STFS_ERR_INVALID_ARG;
        }
        printf("gpt: disk_sectors_reported=%llu disk_sectors_effective=%llu shrink_blocks=%u probe_retries=%u\n",
               (unsigned long long)(total_reported), (unsigned long long)total_dev, shrink,
               probe_retries);
        if (total_dev != total_reported) {
            /* 整盘分区（count 直到自报末尾）时，按实测边界收紧，避免越界被拒 */
            if (start + count == total_reported * (uint64_t)mul) {
                count = total_dev * (uint64_t)mul - start;
                printf("gpt: 分区末端按实测边界收紧 count_sectors=%llu\n",
                       (unsigned long long)count);
            }
        }
    }

    /* (1) 保护性 MBR：类型 0xEE（UEFI 规范固定值，不是 StFS 类型标识），覆盖 [1, 末 LBA]。
     * 覆盖长度与下面的 GPT 一样按**设备 LBA**（4Kn 上写 512 B 单位会夸大 8 倍）；
     * 写到**整个设备块**（首 512 B = MBR，其余零）：块大小 > 512 时 LBA0 只剩前 512 B
     * 可用，把块内残留一并清掉（规范允许，且避免旧表残渣）。mul == 1 时逐字节不变。 */
    memset(&pmbr, 0, sizeof(pmbr));
    memset(&p, 0, sizeof(p));
    p.start_lba = 1u;
    if (total_dev > 1u) {
        /* 块数超过 2^32−1 时按 UEFI 惯例写 0xFFFFFFFF（字段只有 32 位）。 */
        p.count = (total_dev - 1u > UINT64_C(0xFFFFFFFF))
                      ? UINT64_C(0xFFFFFFFF) : (total_dev - 1u);
    } else {
        p.count = 1u;
    }
    p.type_byte = (uint8_t)D0_MBR_TYPE_PROTECTIVE;
    p.bootable = 0u;
    rc = d0_mbr_add_partition(&pmbr, &p, &slot);
    if (rc != STFS_OK) {
        fprintf(stderr, "建保护分区失败（%d）\n", (int)rc);
        return rc;
    }
    rc = d0_mbr_generate(&pmbr, sec, sizeof(sec));
    if (rc != STFS_OK) {
        fprintf(stderr, "生成保护性 MBR 失败（%d）\n", (int)rc);
        return rc;
    }
    memset(blk, 0, sizeof(blk));
    memcpy(blk, sec, sizeof(sec));
    rc = mk_write_exact(&v->base, 0u, mul, blk, "写保护性 MBR");
    if (rc != STFS_OK) {
        return rc;
    }

    /* (2) StFS 分区描述：类型 GUID 取自 stfs.h 单一事实源（字符串 -> 16 字节显示序）。 */
    /* 显示序转换的唯一实现点（共享设施 stfs_fx_guid_to_bytes，本函数不自己解析 GUID）。 */
    /* ★ 落盘 GUID 与打印 GUID 用**同一个**表达式（mk_gpt_type_guid_str）——
     *   防止出现"打印写 A、落盘写 B"这类文案与实现不一致（d0_mkfs.c:1188 的旧注释就是同类问题）。 */
    stfs_fx_guid_to_bytes(type_guid, mk_gpt_type_guid_str(legacy_stfs));
    memset(&geom, 0, sizeof(geom));
    /* ★ 4Kn 修正的三处之一：总 LBA 与块大小都按**设备**表达（表头字段即设备 LBA）。 */
    geom.total_lbas = total_dev;
    geom.block_bytes = v->device_block_size;
    mk_uuid_of(geom.disk_guid, "stfs-disk", disk_sectors);

    memset(&p, 0, sizeof(p));
    /* ★ 修正之二：表头里的 FirstLBA/LastLBA 也必须是**设备 LBA**（分区起始字节不变）。 */
    p.start_lba = start / (uint64_t)mul;
    p.count = count / (uint64_t)mul;
    p.present = 1u;
    memcpy(p.type_guid, type_guid, sizeof(type_guid));
    /* StFS 标识：分区名 StFS:<label>（label 为空/缺省 => StFS），UTF-16 截断保留 NUL；
     * 唯一 GUID 由固定命名空间 stfs-gpt-partition:<label>:<start>:<count> 确定性派生。 */
    {
        char gseed[160];
        size_t pi = 0u;
        const char *lbl = (label != NULL) ? label : "";

        for (i = 0u; i < D0_GPT_NAME_CHARS; i++) {
            p.name[i] = 0u;
        }
        if (lbl[0] != '\0') {
            pi = mk_utf16_put("StFS:", p.name, (size_t)D0_GPT_NAME_CHARS, pi);
            pi = mk_utf16_put(lbl, p.name, (size_t)D0_GPT_NAME_CHARS, pi);
        } else {
            pi = mk_utf16_put("StFS", p.name, (size_t)D0_GPT_NAME_CHARS, pi);
        }
        (void)pi;
        snprintf(gseed, sizeof(gseed), "stfs-gpt-partition:%s:%llu:%llu", lbl,
                 (unsigned long long)start, (unsigned long long)count);
        mk_uuid_of(p.unique_guid, gseed, 0ull);
    }
    p.attrs = 0u;

    /* (3) 生成 GPT 表（摆位与 CRC 由 D0 单点推导/计算）。 */
    memset(&t, 0, sizeof(t));
    rc = d0_gpt_generate(&p, 1u, &geom, &t);
    if (rc != STFS_OK) {
        fprintf(stderr, "生成 GPT 失败（%d）：start=%llu count=%llu total_lbas=%llu\n", (int)rc,
                (unsigned long long)start, (unsigned long long)count,
                (unsigned long long)disk_sectors);
        return rc;
    }

    /* ★ 增断言（只加不减，不改既有行为）：落盘位置必须与 D0 的**唯一推导点**逐值一致，
     * 且分区范围必须落在 D0 给出的可用区间内（A ≥ first_usable、A+B−1 ≤ last_usable）。
     * 推导用**同一公开接口**（不在此重写公式）——修前这里没有任何断言。 */
    memset(&lay, 0, sizeof(lay));
    rc = d0_geometry_gpt_layout_bs(total_dev, 0u, v->device_block_size, &lay);
    if (rc != STFS_OK) {
        fprintf(stderr, "GPT 摆位推导失败（%d）：total_dev=%llu 块=%u B\n", (int)rc,
                (unsigned long long)total_dev, (unsigned)v->device_block_size);
        return rc;
    }
    if (t.primary_entry_lba != lay.primary_entry_lba ||
        t.backup_entry_lba != lay.backup_entry_lba ||
        t.backup_header_lba != lay.backup_header_lba ||
        t.disk_last_lba != lay.backup_header_lba) {
        fprintf(stderr, "GPT 摆位与 D0 推导不一致（生成=%llu/%llu/%llu/%llu，"
                        "推导=%llu/%llu/%llu）⇒ 拒：表头字段会与盘上字节位置不符\n",
                (unsigned long long)t.primary_entry_lba,
                (unsigned long long)t.backup_entry_lba,
                (unsigned long long)t.backup_header_lba,
                (unsigned long long)t.disk_last_lba,
                (unsigned long long)lay.primary_entry_lba,
                (unsigned long long)lay.backup_entry_lba,
                (unsigned long long)lay.backup_header_lba);
        return STFS_ERR_CORRUPT;
    }
    if (p.start_lba < lay.usable.first_usable_lba ||
        (p.start_lba + p.count - 1u) > lay.usable.last_usable_lba) {
        fprintf(stderr, "分区 [%llu,%llu]（设备 LBA）越出 GPT 可用区 [%llu,%llu] ⇒ 拒（不截断）\n",
                (unsigned long long)p.start_lba,
                (unsigned long long)(p.start_lba + p.count - 1u),
                (unsigned long long)lay.usable.first_usable_lba,
                (unsigned long long)lay.usable.last_usable_lba);
        return STFS_ERR_INVALID_ARG;
    }

    printf("gpt: layout 主表头@1 主条目@%llu 备条目@%llu 备表头@%llu（disk_last=%llu 条目数=%u）\n",
           (unsigned long long)t.primary_entry_lba, (unsigned long long)t.backup_entry_lba,
           (unsigned long long)t.backup_header_lba, (unsigned long long)t.disk_last_lba,
           (unsigned)t.entry_count);
    printf("gpt: 设备块=%u B 圆整比=%u 总设备 LBA=%llu 分区=%llu+%llu（设备 LBA）"
           " 可用区=[%llu,%llu]\n",
           (unsigned)v->device_block_size, (unsigned)mul, (unsigned long long)total_dev,
           (unsigned long long)p.start_lba, (unsigned long long)p.count,
           (unsigned long long)lay.usable.first_usable_lba,
           (unsigned long long)lay.usable.last_usable_lba);

    /* ★负对照（**默认关，TEST-ONLY**）：`D0_SIM_BAD_BACKUP=be0|bh|both` 在**落盘之前**
     *   把备份那一份的 1 个字节故意写错（模拟「备表写坏了」）。存在的理由是判据②/③：
     *   没有它，「写坏了没人发现」这条只能靠嘴说 —— 有了它，同一条产品命令就能拿出
     *   「备表坏 ⇒ 仍报 OK」/「备表坏 ⇒ 拒并指出坏在哪」两种读数。
     *   注意：它只改**将要写到盘上的缓冲区**（不是事后去戳镜像），所以盘上那一个字节
     *   是这条命令自己写下去的，与「设备把备份写坏了」是同一类故障。 */
    /* 实现在 d0_mkfs_gpt_proof.c（同一段代码搬出，文案/顺序不变）。 */
    rc = mk_gpt_sim_bad_backup(&t);
    if (rc != STFS_OK) {
        return rc;
    }
    /* (4) 落盘：设备 LBA × mul = 512 B FS 扇区 LBA（包 20 的 write_sectors 恒以 512 B
     * 为单位 ⇒ 这是"设备 LBA → 盘上字节"的唯一换算点）。表头写满**整个设备块**
     * （零填充）：4Kn 上写半块会退化成设备层读改写，且表头本身必须整块对齐。 */
    memset(blk, 0, sizeof(blk));
    memcpy(blk, &t.primary, sizeof(t.primary));
    rc = mk_write_exact(&v->base, 1u * (uint64_t)mul, mul, blk, "写主 GPT 表头");
    if (rc != STFS_OK) {
        return rc;
    }

    sectors = (uint32_t)(((uint64_t)t.entry_count * (uint64_t)D0_GPT_ENTRY_BYTES) /
                         (uint64_t)STFS_ST_SECTOR_BYTES);
    if (sectors == 0u || (sectors % mul) != 0u) {
        fprintf(stderr, "GPT 条目数组字节数异常（entry_count=%u sectors=%u mul=%u）\n",
                (unsigned)t.entry_count, (unsigned)sectors, (unsigned)mul);
        return STFS_ERR_CORRUPT;
    }
    rc = mk_write_exact(&v->base, t.primary_entry_lba * (uint64_t)mul, sectors,
                        (const uint8_t *)t.entries, "写主 GPT 条目数组");
    if (rc != STFS_OK) {
        return rc;
    }
    rc = mk_write_exact(&v->base, t.backup_entry_lba * (uint64_t)mul, sectors,
                        (const uint8_t *)t.backup_entries, "写备份 GPT 条目数组");
    if (rc != STFS_OK) {
        return rc;
    }
    memset(blk, 0, sizeof(blk));
    memcpy(blk, &t.backup, sizeof(t.backup));
    rc = mk_write_exact(&v->base, t.backup_header_lba * (uint64_t)mul, mul, blk, "写备份 GPT 表头");
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★写后回读校验：备份表头读不到/不一致 ⇒ 红（不许报 OK 却备份不存在）。 */
    memset(rblk, 0, sizeof(rblk));
    done = 0u;
    timed_out = 0u;
    rc = v->base.read_sectors(&v->base, t.backup_header_lba * (uint64_t)mul, mul, rblk,
                              mk_io_timeout_ms(), &done, &timed_out);
    if (rc != STFS_OK || done != mul || timed_out != 0u) {
        fprintf(stderr, "备份 GPT 表头**回读失败**：rc=%d done=%u/%u to=%u（备份不存在 ⇒ 拒）\n",
                (int)rc, (unsigned)done, (unsigned)mul, (unsigned)timed_out);
        return STFS_ERR_CORRUPT;
    }
    if (memcmp(rblk, blk, (size_t)v->device_block_size) != 0) {
        fprintf(stderr, "备份 GPT 表头**回读不一致**（lba=%llu）⇒ 拒\n",
                (unsigned long long)t.backup_header_lba);
        return STFS_ERR_CORRUPT;
    }
    printf("gpt: backup_header_readback=OK lba=%llu\n",
           (unsigned long long)t.backup_header_lba);

    /* ★写后自证（**不是可选步骤**）：主/备表写完之后从盘上回读四段字节，交给 D0 的
     *   `d0_gpt_verify_mirror()` 判「主备互为镜像」。修前本函数只回读**备份表头**那一块，
     *   ⇒ 备份条目数组写坏 / 备份表头字段写错 / 两侧同向写坏，都能拿到 D0_MKFS_OK。
     *   这一段**不受 `--no-verify` 管**：那是总账回读（40 层）的开关；这里是「分区表写
     *   完了没有」的落盘判据，关掉它等于允许一条命令报成功后盘上没有可用备份表。 */
    {
        mk_gpt_proof_io_t pio;

        pio.dev = &v->base;
        pio.mul = mul;
        pio.entry_sectors = sectors;
        pio.io_timeout_ms = mk_io_timeout_ms();
        rc = mk_gpt_postwrite_proof(&t, &pio);
    }
    if (rc != STFS_OK) {
        fprintf(stderr, "gpt: **写后自证失败**（回读 + d0_gpt_verify_mirror 判据）=%d ⇒ 拒："
                        "主/备 GPT 没有互为镜像（不报 D0_MKFS_OK）\n", (int)rc);
        return rc;
    }

    /* 盘上字节位置自证（与 07 的宿主侧读回互为独立路：这里是工具自述，07 是逐字节解析）。 */
    printf("gpt: 盘上字节 主表头@%llu 主条目@%llu 备条目@%llu 备表头@%llu 末字节@%llu\n",
           (unsigned long long)(1u * (uint64_t)mul * STFS_ST_SECTOR_BYTES),
           (unsigned long long)(t.primary_entry_lba * (uint64_t)mul * STFS_ST_SECTOR_BYTES),
           (unsigned long long)(t.backup_entry_lba * (uint64_t)mul * STFS_ST_SECTOR_BYTES),
           (unsigned long long)(t.backup_header_lba * (uint64_t)mul * STFS_ST_SECTOR_BYTES),
           (unsigned long long)(total_dev * (uint64_t)mul * STFS_ST_SECTOR_BYTES - 1u));
    printf("gpt: 纯 GPT 落盘 PMBR@0 主表头@1 主条目@%llu 备条目@%llu 备表头@%llu\n",
           (unsigned long long)t.primary_entry_lba, (unsigned long long)t.backup_entry_lba,
           (unsigned long long)t.backup_header_lba);
    printf("gpt: part start_lba=%llu count_sectors=%llu type_guid=%s disk_sectors=%llu 条目数=%u\n",
           (unsigned long long)start, (unsigned long long)count,
           mk_gpt_type_guid_str(legacy_stfs),
           (unsigned long long)disk_sectors, (unsigned)t.entry_count);
    return STFS_OK;
}

/** `--whole-disk`：用 D0 的公开接口写 MBR（类型字节取自 stfs.h 单一事实源）。 */
static stfs_status_t mk_write_mbr(mk_vol_t *v, uint64_t start, uint64_t count,
                                  uint64_t disk_sectors)
{
    d0_mbr_table_t t;
    d0_partition_t p;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint8_t blk[MK_MAX_DEVICE_BLOCK];
    uint32_t slot = 0u;
    uint32_t mul;
    uint64_t total_dev;
    stfs_status_t rc;

    /* (0) 设备块大小（**实测**，与 mk_write_gpt 同一判据）：本函数只把它用于
     * ① "MBR 占满整个设备块（LBA0 在块 > 512 时只剩前 512 B 可用）"、
     * ② "残留 GPT 头/备份头的位置按设备 LBA 折算"。
     * ★ 刻意**不**改 MBR 分区项的 start/count 单位：本工具链的 `mk_find_partition()`
     *   与 D0 的 `d0_mbr_parse()` 都按 **512 B FS 扇区**读这两个字段（`--verify-only`
     *   依赖它回读），改成设备 LBA 会让**自己的回读路径**在 4Kn 上自相矛盾。
     *   该不一致已上报，属需要裁定的独立改动（MBR 条目单位 + 解析器一起动）。 */
    if (v->device_block_size < STFS_ST_SECTOR_BYTES ||
        v->device_block_size > MK_MAX_DEVICE_BLOCK ||
        (v->device_block_size & (v->device_block_size - 1u)) != 0u) {
        fprintf(stderr, "设备块大小不可用（%u B）⇒ 拒（见 mk_write_gpt 同款判据）\n",
                (unsigned)v->device_block_size);
        return STFS_ERR_INVALID_ARG;
    }
    mul = v->device_block_size / (uint32_t)STFS_ST_SECTOR_BYTES;
    if ((disk_sectors % (uint64_t)mul) != 0u) {
        fprintf(stderr, "介质容量 %llu×512 B 不是设备块 %u B 的整数倍 ⇒ 拒（不截断）\n",
                (unsigned long long)disk_sectors, (unsigned)v->device_block_size);
        return STFS_ERR_INVALID_ARG;
    }
    total_dev = disk_sectors / (uint64_t)mul;

    memset(&t, 0, sizeof(t));
    memset(&p, 0, sizeof(p));
    p.start_lba = start;
    p.count = count;
    p.type_byte = (uint8_t)STFS_MBR_TYPE_BYTE;   /* 单一事实源（AC-D0.16） */
    p.bootable = 0u;
    /*
     * 规范性两笔（任务 g1；仍**只经 D0 公开接口**——CHS/签名是
     * d0_partition_t / d0_mbr_table_t 的调用方字段，D0 原样落盘、不生成）：
     *   ① CHS_start / CHS_end：按真盘惯例几何（255/63）换算，两条路径
     *      （--image / --disk）同一份算法 ⇒ 产物逐字节一致；
     *   ② 磁盘签名（0x1B8）：确定性非 0 值（见 mk_disk_signature 注释）。
     */
    mk_lba_to_chs(start, p.start_chs);
    mk_lba_to_chs(start + count - 1u, p.end_chs);
    {
        uint32_t sig = mk_disk_signature(start, count, disk_sectors);
        t.disk_signature[0] = (uint8_t)(sig & 0xFFu);
        t.disk_signature[1] = (uint8_t)((sig >> 8u) & 0xFFu);
        t.disk_signature[2] = (uint8_t)((sig >> 16u) & 0xFFu);
        t.disk_signature[3] = (uint8_t)((sig >> 24u) & 0xFFu);
    }

    rc = d0_mbr_add_partition(&t, &p, &slot);
    if (rc != STFS_OK) {
        fprintf(stderr, "建分区失败（%d）：start=%llu count=%llu\n", (int)rc,
                (unsigned long long)start, (unsigned long long)count);
        return rc;
    }
    rc = d0_mbr_generate(&t, sec, sizeof(sec));
    if (rc != STFS_OK) {
        fprintf(stderr, "生成 MBR 失败（%d）\n", (int)rc);
        return rc;
    }
    /* MBR 写满**整个设备块**（首 512 B = MBR，其余零）：块 > 512 时 LBA0 只有前 512 B
     * 是分区表，把块内残留一并清掉（避免旧 512e 布局的残渣留在同一个设备块里）。
     * mul == 1（512e/镜像）时写入的字节与修前**逐字节相同**。 */
    memset(blk, 0, sizeof(blk));
    memcpy(blk, sec, sizeof(sec));
    /* 与 GPT 路径**同一条**写原语（回读自证 + 自适应预算）：STFS_SAFEPATH_IO_TIMEOUT_MS
     * （100 ms）是内核零阻塞契约，不是宿主介质预算 —— 2026-12-14 实测这条写在新镜像上
     * 可达 5–14 s，旧实现于是把「漫」直接当失败。 */
    rc = mk_write_exact(&v->base, 0u, mul, blk, "写分区表");
    if (rc != STFS_OK) {
        fprintf(stderr, "写分区表失败：rc=%d（判据与重试见上）\n", (int)rc);
        return rc;
    }
    printf("mbr: slot=%u type=%u start_lba=%llu count_sectors=%llu disk_sectors=%llu\n",
           (unsigned)slot, (unsigned)p.type_byte, (unsigned long long)start,
           (unsigned long long)count, (unsigned long long)disk_sectors);
    printf("mbr: disk_signature=%02x%02x%02x%02x chs_start=%02x%02x%02x chs_end=%02x%02x%02x\n",
           (unsigned)t.disk_signature[3], (unsigned)t.disk_signature[2],
           (unsigned)t.disk_signature[1], (unsigned)t.disk_signature[0],
           (unsigned)p.start_chs[0], (unsigned)p.start_chs[1], (unsigned)p.start_chs[2],
           (unsigned)p.end_chs[0], (unsigned)p.end_chs[1], (unsigned)p.end_chs[2]);

    /* 清除**残留 GPT** —— 真机实测（2026-09-29，一块老机械盘）：
     * 该盘以前是 GPT 分区表，只写 MBR 会在 **LBA1** 留下合法 GPT 头（备份 GPT 在末扇区），
     * 形成"混合分区表"⇒ 之后 `--verify-only` 的介质识别**先看到合法 GPT**，
     * 就拒绝按 MBR 定位 StFS 分区（实测 `result: D0_MKFS_PROBLEM`）。
     * 加性：只在本函数内多写两个**零块**（不引入新参数、不改 `--image` 语义），
     * 介质是文件镜像时等价成立。写失败只警告（不掩盖后续步骤的真实结论）。
     * ★ 4Kn 修正：位置按**设备 LBA**（LBA1 与末 LBA），并写满整个设备块——
     *   修前写的是 512 B 单位下的字节 512 / 容量−512，在 4Kn 上落在**设备块 0 内部**
     *   与**末块内部偏移 3584**，根本没清到真正的 GPT 头位置（盘上字节证据见上报）。 */
    {
        uint64_t last = (total_dev > 0u) ? (total_dev - 1u) : 0u;
        stfs_status_t rc1;
        int cleared = 1;

        memset(blk, 0, sizeof(blk));
        rc1 = mk_write_exact(&v->base, 1u * (uint64_t)mul, mul, blk, "清 GPT 头（设备 LBA1）");
        if (rc1 != STFS_OK) {
            fprintf(stderr, "警告：清 GPT 头（设备 LBA1 = 字节 %llu）失败 rc=%d —— "
                            "该盘可能仍是混合分区表\n",
                    (unsigned long long)(1u * (uint64_t)mul * STFS_ST_SECTOR_BYTES), (int)rc1);
            cleared = 0;
        }
        if (last > 1u) {
            rc1 = mk_write_exact(&v->base, last * (uint64_t)mul, mul, blk,
                                "清备份 GPT（末设备 LBA）");
            if (rc1 != STFS_OK) {
                fprintf(stderr, "警告：清备份 GPT（设备 LBA %llu = 字节 %llu）失败 rc=%d\n",
                        (unsigned long long)last,
                        (unsigned long long)(last * (uint64_t)mul * STFS_ST_SECTOR_BYTES),
                        (int)rc1);
                cleared = 0;
            }
        }
        /* ★文案必须有牙（2026-12-14 现场）：旧实现**无条件**打印「已清除 GPT 残留」——
         *   实测这条写在新镜像上一直超时失败（只打警告），日志却在说清干净了。 */
        if (cleared != 0) {
            printf("gpt: 已清除 GPT 残留（设备 LBA1 + 末设备 LBA %llu；块=%u B 圆整比=%u）"
                   "⇒ 纯 MBR 布局\n",
                   (unsigned long long)last, (unsigned)v->device_block_size, (unsigned)mul);
        } else {
            printf("gpt: **未能确认** GPT 残留已清除（设备 LBA1 / 末设备 LBA %llu；见上方警告）"
                   "⇒ 该盘可能是混合分区表\n",
                   (unsigned long long)last);
        }
    }
    return STFS_OK;
}

/** `--partition`：从镜像里**用 D0 的解析器**找出 StFS 分区（分区表由别人写）。 */
static stfs_status_t mk_find_partition(mk_vol_t *v, uint64_t *out_start,
                                       uint64_t *out_count, uint32_t allow_non_mbr)
{
    uint8_t sec0[STFS_ST_SECTOR_BYTES];
    uint8_t sec1[STFS_ST_SECTOR_BYTES];
    d0_mbr_table_t mbr;
    d0_table_kind_t kind = D0_TABLE_NONE;
    uint32_t done = 0u, timed_out = 0u;
    uint32_t k;
    stfs_status_t rc;

    rc = v->base.read_sectors(&v->base, 0u, 1u, sec0, mk_io_timeout_ms(),
                              &done, &timed_out);
    if (rc != STFS_OK || done != 1u) {
        return (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
    }
    if (allow_non_mbr == 0u && d0_mbr_signature_ok(sec0, sizeof(sec0)) == 0) {
        fprintf(stderr, "镜像 LBA0 不是 MBR（本工具的单分区模式需 MBR 分区表）\n");
        return STFS_ERR_NOT_SUPPORTED;
    }
    done = 0u;
    rc = v->base.read_sectors(&v->base, 1u, 1u, sec1, mk_io_timeout_ms(),
                              &done, &timed_out);
    if (rc != STFS_OK || done != 1u) {
        return (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
    }
    rc = d0_disk_classify(sec0, sizeof(sec0), sec1, sizeof(sec1), &kind);
    if (rc != STFS_OK) {
        fprintf(stderr, "盘级判定失败（%d）\n", (int)rc);
        return rc;
    }
    if (kind != D0_TABLE_MBR) {
        /* **混合分区表**的真机处置（2026-09-29 实测：一块老盘以前是 GPT，
         * 只写 MBR 会在 LBA1 留下合法 GPT 头）。
         * 旧文案"请用 --start-lba/--count-sectors 显式指定"是**误导**：本文件的 `--verify-only`
         * 有意**不采信命令行偏移**（避免"命令行偏移 ≠ 盘上偏移"读到错位置），给了参数也不会放行。
         * 诚实处置：**先看 LBA0 的 MBR 里有没有 StFS 分区** —— 有则按 MBR 优先（继续），
         * 没有才报错并给出真正可行的处置。 */
        memset(&mbr, 0, sizeof(mbr));
        if (d0_mbr_parse(sec0, sizeof(sec0), &mbr) == STFS_OK) {
            for (k = 0u; k < D0_MBR_MAX_PRIMARY; ++k) {
                if (mbr.parts[k].present != 0u &&
                    mbr.parts[k].type_byte == (uint8_t)STFS_MBR_TYPE_BYTE) {
                    fprintf(stderr, "注意：LBA1 残留合法 GPT（kind=%d），但 LBA0 的 MBR 有 StFS 分区"
                                    "（slot=%u）⇒ **按 MBR 定位**"
                                    "（混合分区表；建议重新格式化以清除残留）\n",
                            (int)kind, (unsigned)k);
                    *out_start = mbr.parts[k].start_lba;
                    *out_count = mbr.parts[k].count;
                    printf("part: slot=%u start_lba=%llu count_sectors=%llu (mbr-priority)\n",
                           (unsigned)k, (unsigned long long)*out_start,
                           (unsigned long long)*out_count);
                    return STFS_OK;
                }
            }
        }
        fprintf(stderr, "LBA1 有合法 GPT（kind=%d）且 LBA0 的 MBR 里没有 StFS 分区：\n"
                        "  ⇒ 属**混合/纯 GPT** 布局，本工具不按 GPT 定位（有意：避免读错位置）。\n"
                        "  ⇒ 处置：重新 `--whole-disk` 格式化（会一并清除 GPT 残留），"
                        "或手动清 LBA1 与末扇区。\n", (int)kind);
        return STFS_ERR_NOT_SUPPORTED;
    }
    memset(&mbr, 0, sizeof(mbr));
    rc = d0_mbr_parse(sec0, sizeof(sec0), &mbr);
    if (rc != STFS_OK) {
        fprintf(stderr, "解析 MBR 失败（%d）\n", (int)rc);
        return rc;
    }
    for (k = 0u; k < D0_MBR_MAX_PRIMARY; ++k) {
        if (mbr.parts[k].present != 0u &&
            mbr.parts[k].type_byte == (uint8_t)STFS_MBR_TYPE_BYTE) {
            *out_start = mbr.parts[k].start_lba;
            *out_count = mbr.parts[k].count;
            printf("part: slot=%u start_lba=%llu count_sectors=%llu\n", (unsigned)k,
                   (unsigned long long)*out_start, (unsigned long long)*out_count);
            return STFS_OK;
        }
    }
    fprintf(stderr, "MBR 里没有类型字节 %u 的分区\n", (unsigned)STFS_MBR_TYPE_BYTE);
    return STFS_ERR_NOT_FOUND;
}

/* GPT 分区定位与写后自证已独立到 d0_mkfs_gpt_locate.c / d0_mkfs_gpt_proof.c
 * （公开面在各自 .h；本文件只留调用点）。 */

/**
 * 根日志区**首建**（写一个空日志区的头记录）。
 *
 * 缺陷（本批 3️⃣，本工具自己测出来的真缺陷）：`d0_format_volume()` 只写引导表 +
 * 两份总账；`root_log_cluster` 仅作为**指针**登记在总账里，日志区本身**一个字节
 * 都没初始化**。后果不是"少写一块元数据"，而是**新卷继承上一卷的日志**：同一镜像
 * 二次 mkfs 后实测新卷 `root_head` entries=2、`tree` entries=2、`recover` replayed=2、
 * checkpoint 处理 2 条 —— 旧卷条目被新卷当真并**重放**。（口径澄清：`tree=PRESENT`
 * 只表示"根头可读且日志树自洽"，**不是**"文件复活"；该场景实测 `ls /` 并未出现上一卷
 * 的 x，这一层没证到，不写进来。）
 *
 * 分工（与 `tools/stfs_image.c` 的 `--journal` 口径是**同一份**实现，不自建第二份）：
 *   · 头记录的磁盘格式归包 50 的 `journal_layout.c`（唯一实现点；`AC-D0.23` 明令
 *     格式化必须按 50 的布局写日志区头，D0/本工具都不得自己拼盘上字段）；
 *   · `stfs_journal_open()` **显式给 root_cluster** ⇒ 不经总账、不依赖包 40 上下文
 *     （此刻总账刚写完，日志区初始化不该反过来依赖它的可读性）；
 *   · `stfs_journal_head_write()` 写前自校验：自己都验不过的记录绝不落盘。
 *
 * `log_clusters = MK_ROOT_LOG_CLUSTERS = 8` 与 `d0_format_request_t.root_log_cluster`
 * （`MK_ROOT_LOG_CLUSTER = 2`，跨文件区 `MK_CROSSFILE_START = 10`）同源：根区占簇 2..9（2026-12-20 几何放大）。
 */
static stfs_status_t mk_init_root_journal(mk_vol_t *v)
{
    stfs_journal_context_t jctx;
    stfs_journal_open_options_t o;
    stfs_journal_head_init_options_t init;
    stfs_status_t rc;
    uint8_t *scratch;
    uint8_t *headbuf;
    uint32_t payload = STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(v->cluster_size);

    memset(&jctx, 0, sizeof(jctx));
    jctx.struct_size = (uint32_t)sizeof(jctx);
    /* 复用 40 已绑好的同一份存储配置（safe/scratch/cache 同源，不另开第二条 IO 路）。 */
    jctx.storage = v->mctx.storage;

    scratch = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(payload));
    if (scratch == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    jctx.scratch = scratch;
    jctx.scratch_bytes = STFS_JOURNAL_SCRATCH_BYTES(payload);

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = v->cluster_size;
    o.root_cluster = (stfs_cluster_t)MK_ROOT_LOG_CLUSTER;
    rc = stfs_journal_open(&jctx, &o);
    if (rc != STFS_OK) {
        free(scratch);
        fprintf(stderr, "打开日志层失败（rc=%d）⇒ 根日志区未初始化\n", (int)rc);
        return rc;
    }

    /* 头记录长度必须是 ctx 自述的 payload（`head_write` 按此严格校验）。 */
    headbuf = (uint8_t *)malloc(jctx.payload_bytes);
    if (headbuf == NULL) {
        stfs_journal_close(&jctx);
        free(scratch);
        return STFS_ERR_NO_SPACE;
    }
    memset(&init, 0, sizeof(init));
    init.struct_size = (uint32_t)sizeof(init);
    init.layer = STFS_JOURNAL_LAYER_TOP;    /* 根日志区总是顶层 */
    init.folder_id = 1u;                    /* 根文件夹 */
    init.parent_folder_id = 0u;             /* 0 = 无父 */
    init.parent_slot = 0u;
    init.log_clusters = MK_ROOT_LOG_CLUSTERS;
    init.entry_area_clusters = MK_ROOT_ENTRY_CLUSTERS;  /* 条目区 4 簇（2026-12-20 几何放大） */
    init.data_cluster = 0u;                 /* 紧跟条目区 */
    init.data_clusters = MK_ROOT_LOG_CLUSTERS - MK_ROOT_ENTRY_CLUSTERS;
    init.generation = 1u;                   /* 0 是非法世代 */
    rc = stfs_journal_head_init(headbuf, jctx.payload_bytes, &init);
    if (rc == STFS_OK) {
        rc = stfs_journal_head_write(&jctx, (stfs_cluster_t)MK_ROOT_LOG_CLUSTER,
                                     headbuf, jctx.payload_bytes);
    }
    free(headbuf);
    stfs_journal_close(&jctx);
    free(scratch);
    printf("journal_init: root_area_cluster=%u clusters=%u %s rc=%d\n",
           (unsigned)MK_ROOT_LOG_CLUSTER, (unsigned)MK_ROOT_LOG_CLUSTERS,
           (rc == STFS_OK) ? "ok（空日志区：旧卷条目已被覆盖）" : "FAILED", (int)rc);
    return rc;
}

/*
 * 意图记录（marker）的落盘点（工具面）：主份 LBA 3 + 备份 LBA 7。
 *
 * 与 API 路径（`d0_format.c` 的 `d0_vf_marker_write_both`）**同一份字节格式**（构造归 D0），
 * 差别只有 `origin`：工具路径的目标态**含 S5**（根日志区头由本工具写）。
 *
 * 顺序：S0 在**任何卷结构写之前**（此刻分区表已写，但卷内一个字节还没动）；
 *       S8 在自述（完成证明）之后。
 */
static stfs_status_t mk_marker_store(mk_vol_t *v, const d0_marker_t *m, int clear)
{
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint32_t done = 0u;
    uint32_t to = 0u;
    stfs_status_t rc;

    rc = (clear != 0) ? d0_marker_build_clear(sec, m) : d0_marker_build(sec, m);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = v->dev.write_sectors(&v->dev, (uint64_t)D0_MARKER_LBA_PRIMARY, 1u, sec,
                              STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &to);
    if (rc != STFS_OK || done != 1u) {
        return (rc != STFS_OK) ? rc : STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    done = 0u;
    rc = v->dev.write_sectors(&v->dev, (uint64_t)D0_MARKER_LBA_BACKUP, 1u, sec,
                              STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &to);
    if (rc != STFS_OK || done != 1u) {
        return (rc != STFS_OK) ? rc : STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    return STFS_OK;
}
/** 格式化：摆位与卷结构全部经 D0 的公开接口。 */
static stfs_status_t mk_format(mk_vol_t *v, const char *label, uint32_t cluster,
                               d0_format_result_t *out)
{
    d0_format_request_t req;
    stfs_status_t rc;

    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = cluster;
    req.root_log_cluster = MK_ROOT_LOG_CLUSTER;
    req.checkpoint_cluster = MK_CHECKPOINT_CLUSTER;
    req.crossfile_start_cluster = MK_CROSSFILE_START;
    req.crossfile_clusters = MK_CROSSFILE_CLUSTERS;
    req.journal_total_bytes = UINT64_C(65536);
    req.vol_attrs = STFS_VOLATTR_HAS_SECONDARY_LEDGER;
    mk_uuid_of(req.uuid, label, v->part_sectors);
    stfs_fx_guid_to_bytes(req.fs_type_guid, STFS_GPT_TYPE_GUID);  /* 显示序（唯一实现点） */
    strncpy(req.label, label, sizeof(req.label) - 1u);

    {
        /* S0：先记意图（工具路径目标态含 S5 ⇒ origin=TOOL）。失败 ⇒ 不开始格式化。 */
        d0_marker_t mk;
        uint32_t i;

        memset(&mk, 0, sizeof(mk));
        mk.struct_size = (uint32_t)sizeof(mk);
        mk.state = D0_MARKER_STATE_BEGIN;
        mk.seq = 1u;
        mk.origin = D0_MARKER_ORIGIN_TOOL;
        mk.cluster_size = cluster;
        mk.label_len = (uint32_t)strlen(label);
        if (mk.label_len >= (uint32_t)STFS_META_LABEL_BYTES) {
            mk.label_len = (uint32_t)STFS_META_LABEL_BYTES - 1u;
        }
        mk.total_sectors = v->part_sectors;
        mk.vol_attrs = req.vol_attrs;
        mk.journal_total_bytes = req.journal_total_bytes;
        mk.root_log_cluster = (uint64_t)req.root_log_cluster;
        mk.checkpoint_cluster = (uint64_t)req.checkpoint_cluster;
        mk.crossfile_start_cluster = (uint64_t)req.crossfile_start_cluster;
        mk.crossfile_clusters = req.crossfile_clusters;
        for (i = 0u; i < 16u; i++) {
            mk.uuid[i] = req.uuid[i];
            mk.fs_type_guid[i] = req.fs_type_guid[i];
        }
        memcpy(mk.label, req.label, sizeof(mk.label));
        rc = mk_marker_store(v, &mk, 0);
        if (rc != STFS_OK) {
            fprintf(stderr, "S0 写意图记录（LBA %u/%u）失败 rc=%d ⇒ 不开始格式化\n",
                    (unsigned)D0_MARKER_LBA_PRIMARY, (unsigned)D0_MARKER_LBA_BACKUP, (int)rc);
            return rc;
        }
        printf("marker: S0 已写（LBA %u + %u，origin=tool cluster=%u total_sectors=%llu）\n",
               (unsigned)D0_MARKER_LBA_PRIMARY, (unsigned)D0_MARKER_LBA_BACKUP,
               (unsigned)cluster, (unsigned long long)v->part_sectors);
    }
    mk_bind_meta(v);
    rc = d0_format_volume(&v->mctx, &req, v->part_sectors, out);
    if (rc != STFS_OK) {
        fprintf(stderr, "格式化失败：D0 rc=%d（40 层 rc=%d）\n", (int)rc,
                (int)out->format_rc);
        return rc;
    }
    printf("layout: primary_ledger_lba=%llu primary_boot_table_lba=%llu "
           "secondary_ledger_lba=%llu boot_table_backup_lba=%llu usable=%u\n",
           (unsigned long long)out->layout.primary_ledger_lba,
           (unsigned long long)out->layout.primary_boot_table_lba,
           (unsigned long long)out->layout.secondary_ledger_lba,
           (unsigned long long)out->layout.boot_table_backup_lba,
           (unsigned)out->layout.secondary_usable);

    /* 卷结构最后一块：根日志区初始化（否则"新"卷继承上一卷日志，见该函数上方注释）。 */
    rc = mk_init_root_journal(v);
    if (rc != STFS_OK) {
        fprintf(stderr, "格式化失败：根日志区初始化 rc=%d\n", (int)rc);
        return rc;
    }

    /*
     * ★task-200（2026-12-16）：分区**卷头**（v3，512 B）由**包 40 的格式化入口**随总账一起落盘
     * （`d0_format_volume()` → `stfs_meta_ledger_format()`：这是"盘上结构怎么写"的唯一所有者）。
     * 本工具**不再自己写"分区自述"**：v2 的「首扇区 VBR（跳转 + OEM "STFS    " + BPB + 55 AA）
     * + 偏移 1024 的精简超级块」自本版起不是我们的卷首形态（VOLHEAD-DESIGN §3.7）；在这里再写
     * 一遍会把刚写好的卷头覆盖成 BPB ⇒ 新卷立刻被判"混代/CORRUPT"。
     * 保留下来的是**回读读数**（不是自证）：把两个卷头扇区读回来、交给包 20 的
     * `stfs_volhead_verify()` 逐扇区验，让工具输出里看得见"卷头确实在盘上、且是 v3"。
     */
    {
        uint8_t vh_sec[STFS_ST_SECTOR_BYTES];
        uint32_t k;
        stfs_status_t vrc = STFS_OK;

        for (k = 0u; k < 2u; k++) {
            uint32_t vh_lba = (k == 0u) ? (uint32_t)STFS_VOLHEAD_PRIMARY_LBA
                                        : (uint32_t)STFS_VOLHEAD_COPY_LBA;
            uint32_t done = 0u;
            uint32_t to = 0u;
            stfs_volhead_t vh;

            memset(vh_sec, 0, sizeof(vh_sec));
            vrc = v->dev.read_sectors(&v->dev, (uint64_t)vh_lba, 1u, vh_sec,
                                      mk_io_timeout_ms(), &done, &to);
            if (vrc == STFS_OK && done == 1u) {
                memset(&vh, 0, sizeof(vh));
                vh.struct_size = (uint32_t)sizeof(vh);
                vrc = stfs_volhead_verify(vh_sec, (uint32_t)STFS_ST_SECTOR_BYTES, vh_lba, &vh);
                if (vrc == STFS_OK) {
                    printf("volhead: LBA %u 版本=%u 簇=%u 总扇区=%llu 世代=%llu\n",
                           (unsigned)vh_lba, (unsigned)vh.version, (unsigned)vh.cluster_size,
                           (unsigned long long)vh.total_sectors,
                           (unsigned long long)vh.head_generation);
                }
            }
            if (vrc != STFS_OK || done != 1u) {
                fprintf(stderr, "卷头回读失败（LBA %u）rc=%d done=%u ⇒ 格式化不算完成\n",
                        (unsigned)vh_lba, (int)vrc, (unsigned)done);
                return (vrc != STFS_OK) ? vrc : STFS_ERR_INTEGRITY_UNCERTAIN;
            }
        }
    }
    /*
     * S8：把意图记录置为 CLEAR（完成证明 S7 已落盘之后）。
     *
     * 失败**不算格式化失败**：完成证明是自述超级块，它已经在盘上；marker 只是「这次格式化
     * 从哪开始」的记录。清不掉 ⇒ 下一次 `--resume` 看到「自述完整 + marker BEGIN」⇒ 只补
     * 一次清 marker（k=7），幂等。打印出来 ⇒ 不是静默忽略（人能看见它没清掉）。
     */
    {
        d0_marker_t mk;
        uint32_t i;

        memset(&mk, 0, sizeof(mk));
        mk.struct_size = (uint32_t)sizeof(mk);
        mk.state = D0_MARKER_STATE_BEGIN;   /* 只借用字段；build_clear 会换 state */
        mk.seq = 1u;
        mk.origin = D0_MARKER_ORIGIN_TOOL;
        mk.cluster_size = cluster;
        mk.label_len = (uint32_t)strlen(label);
        if (mk.label_len >= (uint32_t)STFS_META_LABEL_BYTES) {
            mk.label_len = (uint32_t)STFS_META_LABEL_BYTES - 1u;
        }
        mk.total_sectors = v->part_sectors;
        mk.vol_attrs = req.vol_attrs;
        mk.journal_total_bytes = req.journal_total_bytes;
        mk.root_log_cluster = (uint64_t)req.root_log_cluster;
        mk.checkpoint_cluster = (uint64_t)req.checkpoint_cluster;
        mk.crossfile_start_cluster = (uint64_t)req.crossfile_start_cluster;
        mk.crossfile_clusters = req.crossfile_clusters;
        for (i = 0u; i < 16u; i++) {
            mk.uuid[i] = req.uuid[i];
            mk.fs_type_guid[i] = req.fs_type_guid[i];
        }
        memcpy(mk.label, req.label, sizeof(mk.label));
        {
            stfs_status_t crc = mk_marker_store(v, &mk, 1);
            printf("marker: S8 清意图记录 rc=%d（%s）\n", (int)crc,
                   (crc == STFS_OK) ? "已清：下次启动无需补全"
                                    : "未清：下次 --resume 只补一次清 marker（幂等、无害）");
        }
    }
    return STFS_OK;
}

/** 回读：40 读总账（含扩展）→ 报三件套与卷级事实。 */
static int mk_verify(mk_vol_t *v)
{
    stfs_meta_ledger_view_t view;
    stfs_meta_boot_probe_result_t probe;
    stfs_status_t rc;

    memset(&view, 0, sizeof(view));
    view.struct_size = (uint32_t)sizeof(view);
    rc = stfs_meta_ledger_load(&v->mctx, &view);
    printf("verify: 40 ledger rc=%d valid=%u ext_valid=%u version=%u cluster=%u "
           "boot_entries=%u root_log=%u checkpoint=%u secondary_lba=%llu "
           "boot_table_lba=%llu boot_table_backup_lba=%llu\n",
           (int)rc, (unsigned)view.valid, (unsigned)view.ext_valid,
           (unsigned)view.version, (unsigned)view.cluster_size,
           (unsigned)view.boot_entry_count, (unsigned)view.root_log_cluster,
           (unsigned)view.checkpoint_cluster,
           (unsigned long long)view.secondary_lba,
           (unsigned long long)view.boot_table_lba,
           (unsigned long long)view.boot_table_backup_lba);
    if (rc != STFS_OK || view.valid == 0u) {
        return 1;
    }
    /*
     * 规则 ⑤（脏盘免疫）：分区自述只信 magic + 版本 + CRC 三者全对的结构；
     * 不合规（含伪造魔数、旧引导扇区残留）一律按未格式化处理 ⇒ 校验失败。
     */
    {
        uint8_t sd_vbr[STFS_ST_SECTOR_BYTES];
        uint8_t sd_super[STFS_ST_SECTOR_BYTES];
        uint32_t sd_done = 0u, sd_to = 0u;
        stfs_status_t src;

        rc = v->dev.read_sectors(&v->dev, 0u, 1u, sd_vbr, mk_io_timeout_ms(),
                                 &sd_done, &sd_to);
        if (rc == STFS_OK && sd_done == 1u) {
            sd_done = 0u;
            rc = v->dev.read_sectors(&v->dev, (uint64_t)STFS_VOLHEAD_COPY_LBA, 1u, sd_super,
                                     mk_io_timeout_ms(), &sd_done, &sd_to);
        }
        if (rc != STFS_OK || sd_done != 1u) {
            fprintf(stderr, "verify: 读分区自述扇区失败 rc=%d done=%u\n",
                    (int)rc, (unsigned)sd_done);
            return 1;
        }
        /* ★task-200：卷头（v3）判据 = 两个扇区各自 `stfs_volhead_verify()` 全对 */
        {
            stfs_volhead_t vh;

            memset(&vh, 0, sizeof(vh));
            vh.struct_size = (uint32_t)sizeof(vh);
            src = stfs_volhead_verify(sd_vbr, (uint32_t)STFS_ST_SECTOR_BYTES,
                                      (uint32_t)STFS_VOLHEAD_PRIMARY_LBA, &vh);
            if (src == STFS_OK) {
                memset(&vh, 0, sizeof(vh));
                vh.struct_size = (uint32_t)sizeof(vh);
                src = stfs_volhead_verify(sd_super, (uint32_t)STFS_ST_SECTOR_BYTES,
                                          (uint32_t)STFS_VOLHEAD_COPY_LBA, &vh);
            }
        }
        printf("verify: volhead rc=%d（0=LBA0/LBA2 两个 v3 卷头各自校验全对）\n", (int)src);
        if (src != STFS_OK) {
            fprintf(stderr, "verify: 分区自述不合规 ⇒ 按未格式化处理（脏盘免疫）\n");
            return 1;
        }
    }
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    rc = stfs_meta_boot_probe(&v->mctx, &probe);
    printf("verify: 40 boot_table rc=%d entry_count=%u kernel_entries=%u bootable=%u\n",
           (int)rc, (unsigned)probe.entry_count, (unsigned)probe.kernel_entries,
           (unsigned)probe.bootable);
    return (rc == STFS_OK) ? 0 : 1;
}

/* ---------------------------------------------------------------- 补全（1a） */

/*
 * 半格式化补全：`--resume`（`--dry-run` 只判定、不写）。
 *
 * 结构（两层，边界清楚）：
 *   · **纯函数层**在 D0（`d0_format_marker.c`）：marker 的构造/自校验、补全动作的
 *     输入检查与「还差哪几步」的计划（`d0_resume_plan`）——不碰设备；
 *   · **执行点**在本文件：读盘观测 → 调计划 → **执行点保护** → 按计划写 → 回读校验。
 *
 * ★ 执行点保护（2026-12-14 人类修正：动作式 ≠ 无保护）：
 *   写之前必须挡住并**给出明确原因**（不是笼统 NOT_SUPPORTED）：
 *     · 介质/句柄只读            ⇒ 「拒绝执行：写保护」
 *     · 打开不了（可能被占用）    ⇒ 「拒绝执行：卷在使用中」
 *     · 没有写回调               ⇒ 「拒绝执行：设备不支持写入」
 *   这三条都是**暂时性**的（换时机/换权限可以再来），与「输入不存在/形状不对/矛盾」
 *   三类永久性结论分开报（D0_ACT_BLOCKED vs D0_ACT_CANNOT / NOT_SUPPORTED）。
 */

/** 一个扇区的直读（不借 40/50 的层，只用于「这个区域现在是空还是非空」的观测）。 */
static stfs_status_t mk_read_one(mk_vol_t *v, uint64_t lba, uint8_t *sec)
{
    uint32_t done = 0u;
    uint32_t timed_out = 0u;
    stfs_status_t rc;

    rc = v->dev.read_sectors(&v->dev, lba, 1u, sec, STFS_SAFEPATH_IO_TIMEOUT_MS,
                             &done, &timed_out);
    if (rc != STFS_OK) {
        return rc;
    }
    if (timed_out != 0u || done != 1u) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    return STFS_OK;
}

static uint32_t mk_sector_blank(const uint8_t *sec)
{
    uint32_t i;

    for (i = 0u; i < (uint32_t)STFS_ST_SECTOR_BYTES; i++) {
        if (sec[i] != 0u) {
            return 0u;
        }
    }
    return 1u;
}

/** 引导文件表：magic + 独立 CRC32C（与包 20 的盘上约定同口径）。 */
static uint32_t mk_boot_table_ok(const uint8_t *sec)
{
    stfs_disk_boot_table_t bt;

    memcpy(&bt, sec, sizeof(bt));
    if (bt.magic != STFS_BOOT_TABLE_MAGIC) {
        return 0u;
    }
    if (bt.crc32c != stfs_sp_crc32c(sec, offsetof(stfs_disk_boot_table_t, crc32c))) {
        return 0u;
    }
    return (bt.entry_count <= 4u) ? 1u : 0u;
}

static void mk_obs_step(uint32_t *dst, int ok, int blank)
{
    *dst = (ok != 0) ? D0_OBS_VALID : ((blank != 0) ? D0_OBS_ABSENT : D0_OBS_BROKEN);
}

/**
 * 簇号 → 分区内 LBA：**唯一实现点在包 30**（`stfs_st_cluster_lba`）。
 *
 * 为什么工具不自己算 `cluster * (cluster_size / 512)`：簇号到 LBA 的映射**不是**线性一条——
 * 30 的几何把卷分成"段"（`stfs_st_geometry_default`：数据段从 `DATA_START_LBA` 起），
 * 簇号在段内连续、跨段要换基址。按线性公式算会读到**另一块区域**（实测：按线性算出来的
 * LBA 16 全是 0，而真正的根日志区头在 LBA 67409 = 数据段起点 + 2 簇）。
 * 故本函数只做"开一个只读的 30 上下文 → 问它 → 关掉"，不含任何换算。
 */
static stfs_status_t mk_cluster_to_lba(mk_vol_t *v, uint64_t cluster, uint64_t *out_lba)
{
    stfs_st_context_t sctx;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_status_t rc;

    memset(&sctx, 0, sizeof(sctx));
    sctx.struct_size = (uint32_t)sizeof(sctx);
    sctx.safe = v->mctx.storage.safe;
    sctx.flags = STFS_ST_OPEN_READ_ONLY;   /* 只问映射，一个字节都不写 */
    sctx.cluster_scratch = v->st_scratch;
    sctx.cluster_scratch_bytes = v->cluster_size;
    sctx.cache_memory = v->bmp_words;
    sctx.cache_slots = MK_BMP_SLOTS;
    sctx.cache_bytes = (uint32_t)((uint64_t)MK_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    sctx.partition_sectors = v->part_sectors;
    sctx.geometry.struct_size = (uint32_t)sizeof(sctx.geometry);
    sctx.geometry.cluster_size = v->cluster_size;
    sctx.geometry.partition_sectors = v->part_sectors;
    rc = stfs_st_open(&sctx, &h);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_st_cluster_lba(&sctx, (stfs_cluster_t)cluster, out_lba);
    (void)stfs_st_close(h);
    return rc;
}
/** 读盘观测（这个动作的输入）。每个区域都用**它自己的判据**判「空/可信/有内容但不可信」。 */
static stfs_status_t mk_resume_observe(mk_vol_t *v, const d0_marker_t *m,
                                       d0_resume_obs_t *o)
{
    d0_format_layout_t lay;
    stfs_meta_ledger_view_t view;
    stfs_meta_ledger_verify_result_t vr;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint8_t vbr[STFS_ST_SECTOR_BYTES];
    uint8_t super_[STFS_ST_SECTOR_BYTES];
    stfs_status_t rc;
    uint32_t blank;
    uint32_t blank_p;

    memset(o, 0, sizeof(*o));
    o->struct_size = (uint32_t)sizeof(*o);
    o->capacity_sectors = v->part_sectors;

    rc = d0_format_layout(v->part_sectors, &lay);
    if (rc != STFS_OK) {
        return rc;
    }

    /* 引导表主/副 */
    blank = 0u;
    rc = mk_read_one(v, lay.primary_boot_table_lba, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    blank = mk_sector_blank(sec);
    mk_obs_step(&o->boot_primary, (int)mk_boot_table_ok(sec), (int)blank);
    if (lay.boot_table_backup_lba != 0u) {
        rc = mk_read_one(v, lay.boot_table_backup_lba, sec);
        if (rc != STFS_OK) {
            return rc;
        }
        blank = mk_sector_blank(sec);
        mk_obs_step(&o->boot_secondary, (int)mk_boot_table_ok(sec), (int)blank);
    } else {
        o->boot_secondary = D0_OBS_ABSENT;
    }

    /*
     * 总账主/副：先看扇区是否全 0（空槽），再用包 40 的**公开读回面**判「可信/有内容但不可信」：
     *   `stfs_meta_ledger_verify()` 的 `primary_ok/secondary_ok` 就是「v1 + 与之一致的 EXT 都读到了」
     *   （与 `fs_check` 同一口径）；跨字段互证要的视图由 `stfs_meta_ledger_load()` 给。
     * `stfs_meta_ledger_read_copy()` 是包 40 的**包内 SPI**（不在公开头），本工具不调它。
     */
    rc = mk_read_one(v, (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    blank_p = mk_sector_blank(sec);
    blank = 0u;
    if (lay.secondary_ledger_lba != 0u) {
        rc = mk_read_one(v, lay.secondary_ledger_lba, sec);
        if (rc != STFS_OK) {
            return rc;
        }
        blank = mk_sector_blank(sec);
    }
    memset(&vr, 0, sizeof(vr));
    vr.struct_size = (uint32_t)sizeof(vr);
    rc = stfs_meta_ledger_verify(&v->mctx, (uint32_t)STFS_CHECK_LEDGER, &vr);
    mk_obs_step(&o->ledger_primary, (rc == STFS_OK && vr.primary_ok != 0u) ? 1 : 0,
                (int)blank_p);
    if (lay.secondary_ledger_lba != 0u) {
        mk_obs_step(&o->ledger_secondary, (rc == STFS_OK && vr.secondary_ok != 0u) ? 1 : 0,
                    (int)blank);
    } else {
        o->ledger_secondary = D0_OBS_ABSENT;
    }
    /* 主总账可信时取它的视图（跨字段互证的另一半）；取自包 40 的装载面，不自己解析。 */
    if (o->ledger_primary == D0_OBS_VALID) {
        memset(&view, 0, sizeof(view));
        view.struct_size = (uint32_t)sizeof(view);
        if (stfs_meta_ledger_load(&v->mctx, &view) == STFS_OK && view.valid != 0u &&
            view.from_secondary == 0u) {
            o->primary_view = view;
        }
    }

    /*
     * 根日志区头：只有工具路径的目标态含它（API 路径不看这一项，交给计划裁定）。
     *
     * ⚠️ 位置不是「簇起始」：包 30 的簇写入把**簇头 8 B** 放在簇首，载荷紧随其后
     *    （`STFS_STORAGE_CLUSTER_HEAD_BYTES` = 8，`stfs_st_cluster_write_headed` 的「位置修正」）。
     *    日志头记录在**载荷区**第 0 字节 ⇒ 扇区内偏移恒为 8（簇大小是 512 的倍数）。
     *    直接按簇首判会永远读到 0 —— 这条在敲代码时踩过一次，写在这里防下一位。
     */
    if (m->cluster_size != 0u) {
        uint64_t jlba = 0u;
        rc = mk_cluster_to_lba(v, m->root_log_cluster, &jlba);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = mk_read_one(v, jlba, sec);
        if (rc != STFS_OK) {
            return rc;
        }
        blank = mk_sector_blank(sec);
        {
            uint32_t magic;
            memcpy(&magic, sec + STFS_STORAGE_CLUSTER_HEAD_BYTES, sizeof(magic));
            mk_obs_step(&o->journal_head, (magic == STFS_JOURNAL_HEAD_MAGIC) ? 1 : 0,
                        (int)blank);
        }
    }

    /* ★task-200：卷头（v3，LBA0 主本 / LBA2 副本）。vbr_present 的语义随之变成
     * 「卷头魔数在不在」（名字保留：它是 `d0_resume_plan` 的输入字段名，改名要连计划层一起动，
     * 属另一卡；这里只把**判据**换成 v3）。 */
    rc = mk_read_one(v, 0u, vbr);
    if (rc != STFS_OK) {
        return rc;
    }
    o->vbr_present = (vbr[0] == (uint8_t)'S' && vbr[1] == (uint8_t)'T' &&
                      vbr[2] == (uint8_t)'F' && vbr[3] == (uint8_t)'S' &&
                      vbr[4] == (uint8_t)'H' && vbr[5] == (uint8_t)'E' &&
                      vbr[6] == (uint8_t)'A' && vbr[7] == (uint8_t)'D')
                         ? D0_OBS_VALID
                         : D0_OBS_ABSENT;
    rc = mk_read_one(v, (uint64_t)STFS_VOLHEAD_COPY_LBA, super_);
    if (rc != STFS_OK) {
        return rc;
    }
    {
        stfs_volhead_t vh0;
        stfs_volhead_t vh2;
        stfs_status_t vrc;

        memset(&vh0, 0, sizeof(vh0));
        vh0.struct_size = (uint32_t)sizeof(vh0);
        memset(&vh2, 0, sizeof(vh2));
        vh2.struct_size = (uint32_t)sizeof(vh2);
        vrc = stfs_volhead_verify(vbr, (uint32_t)STFS_ST_SECTOR_BYTES,
                                  (uint32_t)STFS_VOLHEAD_PRIMARY_LBA, &vh0);
        if (vrc == STFS_OK) {
            vrc = stfs_volhead_verify(super_, (uint32_t)STFS_ST_SECTOR_BYTES,
                                      (uint32_t)STFS_VOLHEAD_COPY_LBA, &vh2);
        }
        blank = (uint32_t)(mk_sector_blank(vbr) != 0u && mk_sector_blank(super_) != 0u);
        mk_obs_step(&o->selfdesc, (vrc == STFS_OK) ? 1 : 0, (int)blank);
    }
    return STFS_OK;
}

static const char *mk_resume_why(uint32_t why)
{
    switch (why) {
    case D0_ACT_WHY_NO_MARKER:        return "输入不存在：LBA 3/7 没有可解析的意图记录（不是我方或不是半格式化）";
    case D0_ACT_WHY_MARKER_RESIDUE:   return "输入形状不对：有我们的魔数但 CRC/字段读不回来（意图不可读）";
    case D0_ACT_WHY_MARKER_AMBIGUOUS: return "输入矛盾：主备两份 marker 同序号但内容不同";
    case D0_ACT_WHY_GEOMETRY:         return "输入不符：marker 记的容量与这块介质的容量不一致";
    case D0_ACT_WHY_LEDGER_CONTRADICT:return "输入矛盾：marker 与主总账陈述的意图不一致";
    case D0_ACT_WHY_NOT_A_PREFIX:     return "输入形状不对：观测到的结构不是任何掉电前缀";
    case D0_ACT_WHY_OLD_FORMAT_MINOR: return "旧档：format minor 旧于本实现（补全不顺手升级）";
    case D0_ACT_WHY_JOURNAL_UNKNOWN:  return "输入不让覆盖：根日志区有内容但既非空也非我们的头";
    case D0_ACT_WHY_PROOF_MISSING:    return "输入矛盾：marker 说已完成但完成证明（自述）不在";
    case D0_ACT_WHY_WRITE_PROTECTED:  return "拒绝执行：写保护";
    case D0_ACT_WHY_VOLUME_IN_USE:    return "拒绝执行：卷在使用中";
    case D0_ACT_WHY_NO_WRITE_CHANNEL: return "拒绝执行：设备不支持写入";
    default:                          return "（无原因码）";
    }
}

static const char *mk_resume_field(uint32_t f)
{
    switch (f) {
    case D0_ACT_FIELD_CLUSTER_SIZE:  return "cluster_size";
    case D0_ACT_FIELD_TOTAL_SECTORS: return "total_sectors";
    case D0_ACT_FIELD_ROOT_LOG:      return "root_log_cluster";
    case D0_ACT_FIELD_CHECKPOINT:    return "checkpoint_cluster";
    case D0_ACT_FIELD_CROSSFILE:     return "crossfile_start_cluster";
    case D0_ACT_FIELD_JOURNAL_BYTES: return "journal_total_bytes";
    case D0_ACT_FIELD_VOL_ATTRS:     return "vol_attrs";
    case D0_ACT_FIELD_UUID:          return "uuid";
    case D0_ACT_FIELD_FS_TYPE_GUID:  return "fs_type_guid";
    case D0_ACT_FIELD_LABEL:         return "label";
    case D0_ACT_FIELD_FORMAT_MINOR:  return "format_minor";
    default:                         return "（无字段）";
    }
}

/** 日志区头的回读校验（S5 完成后）：交给包 50 的**读回面**（不自建第二份解析）。 */
static stfs_status_t mk_check_root_journal(mk_vol_t *v, stfs_cluster_t log_cluster)
{
    stfs_journal_context_t jctx;
    stfs_journal_open_options_t o;
    stfs_journal_head_prefix_t prefix;
    uint8_t *scratch;
    uint8_t *headbuf;
    uint32_t payload = STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(v->cluster_size);
    stfs_status_t rc;

    memset(&jctx, 0, sizeof(jctx));
    jctx.struct_size = (uint32_t)sizeof(jctx);
    jctx.storage = v->mctx.storage;
    scratch = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(payload));
    if (scratch == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    jctx.scratch = scratch;
    jctx.scratch_bytes = STFS_JOURNAL_SCRATCH_BYTES(payload);
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = v->cluster_size;
    o.root_cluster = log_cluster;
    rc = stfs_journal_open(&jctx, &o);
    if (rc != STFS_OK) {
        free(scratch);
        return rc;
    }
    headbuf = (uint8_t *)malloc(jctx.payload_bytes);
    if (headbuf == NULL) {
        stfs_journal_close(&jctx);
        free(scratch);
        return STFS_ERR_NO_SPACE;
    }
    memset(&prefix, 0, sizeof(prefix));
    rc = stfs_journal_head_read(&jctx, log_cluster, headbuf, jctx.payload_bytes, &prefix);
    free(headbuf);
    stfs_journal_close(&jctx);
    free(scratch);
    return rc;
}

/*
 * 执行补全。返回：0 = 目标态成立（或 dry-run 可执行）；1 = 未执行/写失败；
 * 2 = 暂时不能写（BLOCKED，换时机可再来）；3 = NOT_SUPPORTED（旧档）；4 = 需要提权/介质问题。
 */
/* S9 用的裸 IO 预算（ms）与重试次数：写穿/裸写都可能偶发 >100 ms 的盘延迟，这里给足再重试。 */
#define MK_EVENT_AREA_IO_TIMEOUT_MS 5000u
#define MK_EVENT_AREA_IO_ATTEMPTS   3u

/* 事件区（主 256 + 借用 64 槽）归零：空槽不写，非空槽（含撕裂/残骸）清零。
 * 裸 device 直写（不经 L4）的理由见 mk_resume_run 里 S9 的注释；失败一律如实上抛。 */
static stfs_status_t mk_event_area_zero(mk_vol_t *v, uint32_t *out_cleared)
{
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint8_t zeros[STFS_ST_SECTOR_BYTES];
    const uint64_t first = (uint64_t)STFS_LAYOUT_EVENT_LOG_LBA;
    const uint32_t total = (uint32_t)STFS_LAYOUT_EVENT_LOG_SECTORS +
                           (uint32_t)STFS_LAYOUT_EVENT_BORROW_SECTORS;
    uint32_t i, cleared = 0u;

    if (out_cleared != NULL) { *out_cleared = 0u; }
    if (v == NULL || v->dev.write_sectors == NULL || v->dev.read_sectors == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v->part_sectors < first + (uint64_t)total) {
        return STFS_ERR_NO_SPACE; /* 分区装不下事件区：如实报，不越界写 */
    }
    memset(zeros, 0, sizeof(zeros));
    for (i = 0u; i < total; i++) {
        stfs_status_t rc = STFS_ERR_TIMEOUT;
        uint32_t done = 0u, to = 0u, attempt, k;
        int nonzero = 0;

        for (attempt = 0u; attempt < MK_EVENT_AREA_IO_ATTEMPTS; attempt++) {
            done = 0u; to = 0u;
            rc = v->dev.read_sectors(&v->dev, first + (uint64_t)i, 1u, sec,
                                     MK_EVENT_AREA_IO_TIMEOUT_MS, &done, &to);
            if (rc == STFS_OK && done == 1u) { break; }
            if (rc != STFS_OK && rc != STFS_ERR_TIMEOUT) { break; }
        }
        if (rc != STFS_OK || done != 1u) {
            return (rc == STFS_OK) ? STFS_ERR_INTEGRITY_UNCERTAIN : rc;
        }
        for (k = 0u; k < (uint32_t)STFS_ST_SECTOR_BYTES; k++) {
            if (sec[k] != 0u) { nonzero = 1; break; }
        }
        if (nonzero == 0) { continue; } /* 空槽：不写（正常路径零额外写） */
        for (attempt = 0u; attempt < MK_EVENT_AREA_IO_ATTEMPTS; attempt++) {
            done = 0u; to = 0u;
            rc = v->dev.write_sectors(&v->dev, first + (uint64_t)i, 1u, zeros,
                                      MK_EVENT_AREA_IO_TIMEOUT_MS, &done, &to);
            if (rc == STFS_OK && done == 1u) { break; }
            if (rc != STFS_OK && rc != STFS_ERR_TIMEOUT) { break; }
        }
        if (rc != STFS_OK || done != 1u) {
            return (rc == STFS_OK) ? STFS_ERR_INTEGRITY_UNCERTAIN : rc;
        }
        cleared += 1u;
    }
    if (out_cleared != NULL) { *out_cleared = cleared; }
    return STFS_OK;
}

/*
 * 执行补全。返回：0 = 目标态成立（或 dry-run 可执行）；1 = 未执行/写失败；
 * 2 = 暂时不能写（BLOCKED，换时机可再来）；3 = NOT_SUPPORTED（旧档）；4 = 需要提权/介质问题。
 */
static int mk_resume_run(mk_vol_t *v, int dry_run)
{
    uint8_t sec_p[STFS_ST_SECTOR_BYTES];
    uint8_t sec_b[STFS_ST_SECTOR_BYTES];
    d0_marker_t m;
    d0_resume_obs_t obs;
    d0_resume_plan_t plan;
    d0_format_request_t req;
    d0_format_result_t dres;
    stfs_status_t rc;
    uint32_t i;
    int bad;

    /* ★2026-12-16（SELFHEAL 1b 连带修）：补全的产出必须是意图记录的**纯函数**（C1：同一份
     * marker 补 N 次逐字节相同）。task-200 起 40 的 ledger_format 写了 `created_ns =
     * stfs_meta_now_ns(ctx)`；工具面给 40 上了真实时钟（mk_bind_meta 的 host.now_ns）⇒ 两次补全
     * 的 EXT 里时间戳不同 ⇒ `tools/test_selfheal_1a.py` 的幂等断言（基线 65/1，本单修回 66/0）红。
     * 这里在补全入口把时钟摘掉（同 d0_volume_format：host 回调全 NULL ⇒ created_ns 恒 0）。 */
    v->mctx.host.now_ns = NULL;

    /* ① 读两份意图记录（这个动作的输入）。 */
    rc = mk_read_one(v, (uint64_t)D0_MARKER_LBA_PRIMARY, sec_p);
    if (rc != STFS_OK) {
        printf("resume: 读 LBA %u 失败 rc=%d ⇒ 拒绝执行（介质不可读）\n",
               (unsigned)D0_MARKER_LBA_PRIMARY, (int)rc);
        return 1;
    }
    rc = mk_read_one(v, (uint64_t)D0_MARKER_LBA_BACKUP, sec_b);
    if (rc != STFS_OK) {
        printf("resume: 读 LBA %u 失败 rc=%d ⇒ 拒绝执行（介质不可读）\n",
               (unsigned)D0_MARKER_LBA_BACKUP, (int)rc);
        return 1;
    }
    memset(&m, 0, sizeof(m));
    rc = d0_marker_select(sec_p, sec_b, &m, &i);
    if (rc == STFS_OK) {
        printf("resume: marker 有效（LBA %u/%u）state=%u seq=%u origin=%s cluster=%u "
               "total_sectors=%llu\n",
               (unsigned)D0_MARKER_LBA_PRIMARY, (unsigned)D0_MARKER_LBA_BACKUP,
               (unsigned)m.state, (unsigned)m.seq,
               (m.origin == D0_MARKER_ORIGIN_TOOL) ? "tool" : "api",
               (unsigned)m.cluster_size, (unsigned long long)m.total_sectors);
    }

    /* ② 观测（每个区域用它自己的判据）。marker 无效时也读，便于解释「看到了什么」。 */
    if (m.cluster_size == 0u) {
        /* marker 不可解析：用命令行的簇大小去算区域地址（只用于汇报，不参与写入）。 */
        m.cluster_size = v->cluster_size;
        m.root_log_cluster = (uint64_t)MK_ROOT_LOG_CLUSTER;
    }
    rc = mk_resume_observe(v, &m, &obs);
    if (rc != STFS_OK) {
        printf("resume: 观测读盘失败 rc=%d ⇒ 拒绝执行（未写任何字节）\n", (int)rc);
        return 1;
    }

    /* ③ 计划（纯函数：算不出来就说清缺哪个输入）。 */
    memset(&plan, 0, sizeof(plan));
    rc = d0_resume_plan(sec_p, sec_b, &obs, &plan);
    if (rc != STFS_OK) {
        printf("resume: 计划计算失败 rc=%d ⇒ 拒绝执行（未写任何字节）\n", (int)rc);
        return 1;
    }
    printf("resume: observed_k=%u boot=%u/%u ledger=%u/%u journal=%u vbr=%u selfdesc=%u\n",
           (unsigned)plan.observed_k, (unsigned)obs.boot_primary,
           (unsigned)obs.boot_secondary, (unsigned)obs.ledger_primary,
           (unsigned)obs.ledger_secondary, (unsigned)obs.journal_head,
           (unsigned)obs.vbr_present, (unsigned)obs.selfdesc);

    if (plan.action == D0_ACT_NOOP) {
        printf("resume: 已是目标态（%s）⇒ 零写\n",
               (plan.why == D0_ACT_WHY_ALREADY_COMPLETE) ? "自述完整 + marker 已清" : "");
        printf("resume: DONE（nothing_to_do）\n");
        return 0;
    }
    if (plan.action == D0_ACT_NOT_SUPPORTED) {
        printf("resume: %s（why=%u field=%s expect=%llu got=%llu）⇒ 零写\n",
               mk_resume_why(plan.why), (unsigned)plan.why,
               mk_resume_field(plan.why_field),
               (unsigned long long)plan.expect_value, (unsigned long long)plan.got_value);
        printf("resume: 差什么：需要一次显式升级动作（读旧 EXT → 写新 minor），本阶段不做\n");
        return 3;
    }
    if (plan.action == D0_ACT_CANNOT) {
        printf("resume: %s（why=%u field=%s expect=%llu got=%llu）⇒ 零写\n",
               mk_resume_why(plan.why), (unsigned)plan.why,
               mk_resume_field(plan.why_field),
               (unsigned long long)plan.expect_value, (unsigned long long)plan.got_value);
        return 1;
    }
    printf("resume: 计划 DONE why=%u need_ledger=%u need_journal=%u need_selfdesc=%u "
           "clear_marker=%u\n",
           (unsigned)plan.why, (unsigned)plan.need_ledger, (unsigned)plan.need_journal,
           (unsigned)plan.need_selfdesc, (unsigned)plan.clear_marker);

    /* ④ **执行点保护**（写之前）：只读 / 无写回调 ⇒ BLOCKED + 明确原因。 */
    if (v->dev.write_sectors == NULL) {
        printf("resume: %s ⇒ 零写（BLOCKED，暂时性）\n",
               mk_resume_why(D0_ACT_WHY_NO_WRITE_CHANNEL));
        return 2;
    }
    if (v->uctx.read_only != 0u) {
        printf("resume: %s ⇒ 零写（BLOCKED，暂时性：换可写介质/权限可再来）\n",
               mk_resume_why(D0_ACT_WHY_WRITE_PROTECTED));
        return 2;
    }
    if (dry_run != 0) {
        printf("resume: --dry-run ⇒ 只判定不执行（本步零写）\n");
        return 0;
    }

    /* ⑤ 按计划写（每一步的字节都由 marker 唯一决定 ⇒ 幂等）。 */
    if (plan.need_ledger != 0u) {
        printf("resume: S1..S4（引导表主/副 + 总账主/副，经包 40 的格式化入口）\n");
        rc = d0_marker_to_format_request(&m, &req);
        if (rc == STFS_OK) {
            rc = d0_format_volume(&v->mctx, &req, v->part_sectors, &dres);
        }
        if (rc != STFS_OK) {
            printf("resume: S1..S4 失败 rc=%d（40 rc=%d）⇒ 停在半路；重跑幂等\n",
                   (int)rc, (int)dres.format_rc);
            return 1;
        }
    } else {
        printf("resume: S1..S4 跳过（两份总账都可信）\n");
    }
    if (plan.need_journal != 0u) {
        rc = mk_init_root_journal(v);
        if (rc != STFS_OK) {
            printf("resume: S5（根日志区头）失败 rc=%d ⇒ 停在半路；重跑幂等\n", (int)rc);
            return 1;
        }
    } else {
        printf("resume: S5 跳过（%s）\n",
               (m.origin == D0_MARKER_ORIGIN_API) ? "API 路径的目标态没有根日志区头"
                                                   : "根日志区头已在");
    }
    if (plan.need_selfdesc != 0u) {
        /* ★task-200：S6/S7 = 两个 v3 卷头扇区（主本 LBA0 / 副本 LBA2）。
         * 构造一律走包 20 的 `stfs_volhead_build()`（唯一实现；本工具不排字段），
         * 参数取自 marker（它记了这次格式化的 total_sectors / cluster_size / uuid）。 */
        stfs_volhead_params_t vp;
        uint8_t vh_sec[STFS_ST_SECTOR_BYTES];
        uint32_t k;

        memset(&vp, 0, sizeof(vp));
        vp.struct_size = (uint32_t)sizeof(vp);
        vp.bytes_per_sector = STFS_ST_SECTOR_BYTES;
        vp.cluster_size = m.cluster_size;
        vp.total_sectors = m.total_sectors;
        vp.head_generation = 1ull;
        memcpy(vp.volume_uuid, m.uuid, sizeof(vp.volume_uuid));
        for (k = 0u; k < 2u; k++) {
            uint32_t vh_lba = (k == 0u) ? (uint32_t)STFS_VOLHEAD_PRIMARY_LBA
                                        : (uint32_t)STFS_VOLHEAD_COPY_LBA;
            uint32_t done = 0u;
            uint32_t to = 0u;

            vp.self_lba = vh_lba;
            rc = stfs_volhead_build(vh_sec, &vp);
            if (rc != STFS_OK) {
                printf("resume: 构造卷头失败 rc=%d（几何/入参非法 ⇒ 不写半个卷头）\n", (int)rc);
                return 1;
            }
            rc = v->dev.write_sectors(&v->dev, (uint64_t)vh_lba, 1u, vh_sec,
                                      STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &to);
            if (rc != STFS_OK || done != 1u) {
                printf("resume: S6/S7（卷头 LBA %u）写失败 rc=%d done=%u\n",
                       (unsigned)vh_lba, (int)rc, (unsigned)done);
                return 1;
            }
        }
        printf("resume: S6/S7 已写（v3 卷头 LBA %u 主本 + LBA %u 副本）\n",
               (unsigned)STFS_VOLHEAD_PRIMARY_LBA, (unsigned)STFS_VOLHEAD_COPY_LBA);
    }
    if (plan.clear_marker != 0u) {
        uint8_t clear[STFS_ST_SECTOR_BYTES];
        uint32_t done = 0u;
        uint32_t to = 0u;

        rc = d0_marker_build_clear(clear, &m);
        if (rc == STFS_OK) {
            rc = v->dev.write_sectors(&v->dev, (uint64_t)D0_MARKER_LBA_PRIMARY, 1u, clear,
                                      STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &to);
        }
        if (rc == STFS_OK && done == 1u) {
            done = 0u;
            rc = v->dev.write_sectors(&v->dev, (uint64_t)D0_MARKER_LBA_BACKUP, 1u, clear,
                                      STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &to);
        }
        printf("resume: S8（清 marker）rc=%d done=%u（清不掉无害：下次只补清一次）\n",
               (int)rc, (unsigned)done);
    }

    /* ⑥ 回读校验（不许「补了一部分就当成功」）：同一套读回面重新判。 */
    printf("resume: 回读校验 ----\n");
    bad = mk_verify(v);
    if (bad != 0) {
        printf("resume: 回读校验失败 ⇒ 未达到目标态（重跑幂等，可再来）\n");
        return 1;
    }
    if (m.origin == D0_MARKER_ORIGIN_TOOL) {
        rc = mk_check_root_journal(v, (stfs_cluster_t)m.root_log_cluster);
        printf("resume: 根日志区头回读 rc=%d（0=包 50 的头记录校验通过）\n", (int)rc);
        if (rc != STFS_OK) {
            return 1;
        }
    } else {
        printf("resume: 根日志区头不在目标态内（API 路径）⇒ 不校验\n");
    }
    if (m.origin == D0_MARKER_ORIGIN_TOOL) {
        uint32_t cleared = 0u;

        /* ★S9（2026-12-20）：补全目标态 = **完整格式化后的纯净卷** ⇒ 事件区以空槽（全 0）收尾。
         * 为什么必须做：补全的结构写走 L4 safepath。单笔写是写穿句柄 + 硬超时
         *   `STFS_SAFEPATH_IO_TIMEOUT_MS` = 100 ms；忙盘上偶尔 >100 ms ⇒ 首写报 TIMEOUT（数据可能已落）
         *   ⇒ L4 固定做一次「快速重试」，重试成功时登记一条高优先补充事件
         *   （`QUICK_RETRY_SUPPLEMENT_PENDING`）到事件区 slot 0（LBA `STFS_LAYOUT_EVENT_LOG_LBA` 起），
         *   而 `led_write_sector` 只把 out_retry 置 1 仍报成功、日志逐字不变 ⇒ 同一份 marker 补两次，
         *   一次带事件、一次不带 ⇒ 镜像 sha256 不同（`tools/test_selfheal_1a.py` 字节级幂等断言；
         *   2026-12-20 final3 实测撞到；强制一次写超时实验复现：唯一差异 = 事件区 slot 0 的 9 字节记录）。
         *   被中断那轮格式化的补充登记是陈旧事实；补全还原成「刚格式化好的卷」= 空事件区。
         * 为什么**裸 device 直写**（`v->dev`，不经 L4 `sector_write`）：走 L4 再撞 100 ms 超时又会在
         *   事件区登记新记录（自己制造自己要清的字节）。裸写只回超时/错误码 ⇒ 给 5000 ms 预算 + 有界
         *   重试；清不掉如实报 rc，绝不默默当成功。空槽不写（正常路径只读、零额外写）。 */
        rc = mk_event_area_zero(v, &cleared);
        if (rc != STFS_OK) {
            printf("resume: S9（事件区空槽）失败 rc=%d ⇒ 未达到目标态（重跑幂等，可再来）\n", (int)rc);
            return 1;
        }
        printf("resume: S9 事件区=空槽（清 %u 扇区；裸写，不经 L4）\n", (unsigned)cleared);
    }
    printf("resume: DONE\n");
    return 0;
}
/* ---------------------------------------------------------------- 只读挂载校验 */

/**
 * `--verify-only`：**只读挂载校验**（本函数**不写任何字节**）。
 *
 * 分区定位**只认介质上真实的 MBR**（用 D0 的公开解析器 `d0_mbr_parse`），
 * 不采信命令行给的 `--start-lba` —— 避免"命令行偏移 ≠ 盘上偏移"时读到错位置
 * （那种失败最坏：读到别人的字节却报绿）。随后经包 20 的偏移包装读 40 的总账与引导表。
 *
 * 为什么要有它：真盘首次上真设备后，"格式化成功"只是**自报**；必须有一条**只读**
 * 的独立复核，把跑在真盘上的同一套只读栈（20 → 40）当验收面。
 */
/**
 * 打开**已存在**的卷（只读挂载校验 / 补全共用）：定位分区 → 偏移装配 → 工作区 → 安全路径 → 40 上下文。
 *
 * 分区一律从**介质本身**找（D0 公开解析器）；`--table gpt` 时只按操作者给的 start 认，
 * 长度以盘上 GPT 为准（不猜"哪个分区是 StFS"）。
 * `tag` 只影响打印前缀，不改变行为（verify-only 的输出逐字保持不变）。
 */
static stfs_status_t mk_open_existing(const mk_medium_t *m, uint32_t cluster,
                                      int table_gpt, int have_start, uint64_t want_start,
                                      const char *tag, mk_vol_t *v)
{
    uint64_t s = 0u;
    uint64_t c = 0u;
    uint64_t cap = 0u;
    stfs_status_t rc;

    memset(v, 0, sizeof(*v));
    v->cluster_size = cluster;
    rc = mk_open_base(v, m);
    if (rc != STFS_OK) {
        mk_release(v);
        return rc;
    }
    if (table_gpt != 0) {
        if (have_start == 0) {
            fprintf(stderr, "%s: `--table gpt` 需要显式 --start-lba（GPT 里可能有多个分区，"
                            "本工具不猜哪个是 StFS）\n", tag);
            mk_release(v);
            return STFS_ERR_INVALID_ARG;
        }
        if (v->base.capacity_sectors(&v->base, &cap) != STFS_OK) {
            fprintf(stderr, "%s: 取介质容量失败 ⇒ 中止（未写任何字节）\n", tag);
            mk_release(v);
            return STFS_ERR_INVALID_ARG;
        }
        mk_gpt_locate_io_t lio;

        lio.dev = &v->base;
        lio.device_block_size = v->device_block_size;
        lio.io_timeout_ms = mk_io_timeout_ms();
        rc = mk_find_partition_gpt(&lio, cap, want_start, 0u, 0, &s, &c);
    } else {
        rc = mk_find_partition(v, &s, &c, 0u);
    }
    if (rc != STFS_OK) {
        fprintf(stderr, "%s: 介质上没有可识别的 StFS 分区 —— 中止（未写任何字节）\n", tag);
        mk_release(v);
        return rc;
    }
    printf("%s: 盘上真实分区 start_lba=%llu count_sectors=%llu"
           "（不采信命令行 --start-lba）\n",
           tag, (unsigned long long)s, (unsigned long long)c);
    rc = mk_attach_offset(v, s, c);
    if (rc != STFS_OK) {
        mk_release(v);
        return rc;
    }
    rc = mk_alloc_scratch(v);
    if (rc != STFS_OK) {
        mk_release(v);
        return rc;
    }
    /* 这两条路径都不经 40 的 format（那里会填 safepath）⇒ 必须**自备**包 20 的安全路径表。 */
    rc = stfs_sp_get_safepath_v1(&v->sp);
    if (rc != STFS_OK) {
        fprintf(stderr, "%s: 取包 20 安全路径表失败（rc=%d）\n", tag, (int)rc);
        mk_release(v);
        return rc;
    }
    mk_bind_meta(v);
    v->mctx.safepath = v->sp;
    return STFS_OK;
}
static stfs_status_t mk_verify_only(const mk_medium_t *m, uint32_t cluster,
                                    int table_gpt, int have_start, uint64_t want_start)
{
    mk_vol_t v;
    stfs_status_t rc;
    int bad;

    rc = mk_open_existing(m, cluster, table_gpt, have_start, want_start,
                          "verify-only", &v);
    if (rc != STFS_OK) {
        return rc;
    }
    bad = mk_verify(&v);
    mk_release(&v);
    return (bad == 0) ? STFS_OK : STFS_ERR_CORRUPT;
}


/**
 * `--resume`：对一个**已存在的卷**做半格式化补全（`--dry-run` 只判定不写）。
 *
 * 执行点保护（写之前的**明确拒绝**，不是笼统 NOT_SUPPORTED）：
 *   · 介质以只读方式打开（写保护）        ⇒ exit 2，「拒绝执行：写保护」
 *   · 打不开介质（很可能被别的实例占用）  ⇒ exit 2，「拒绝执行：卷在使用中」
 *   · 设备没有写回调                      ⇒ exit 2，「拒绝执行：设备不支持写入」
 * 这三类都是**暂时性**的；与「输入不存在/形状不对/矛盾」（exit 1/3）分开报。
 */
static stfs_status_t mk_resume_only(const mk_medium_t *m, uint32_t cluster,
                                    int table_gpt, int have_start, uint64_t want_start,
                                    int dry_run, int *out_exit)
{
    mk_vol_t v;
    stfs_status_t rc;
    int r;

    *out_exit = 1;
    rc = mk_open_existing(m, cluster, table_gpt, have_start, want_start, "resume", &v);
    if (rc != STFS_OK) {
        printf("resume: 拒绝执行：卷在使用中（无法以可写方式打开介质 rc=%d；换时机/关掉占用者再来）\n",
               (int)rc);
        *out_exit = 5;
        return STFS_ERR_READ_ONLY;
    }
    r = mk_resume_run(&v, dry_run);
    mk_release(&v);
    switch (r) {
    case 0:
        *out_exit = 0;
        return STFS_OK;
    case 2:
        *out_exit = 5;   /* 暂时性：写保护/无写通道（换时机/权限可再来） */
        return STFS_ERR_READ_ONLY;
    case 3:
        *out_exit = 6;   /* 旧档：选择不升级 */
        return STFS_ERR_NOT_SUPPORTED;
    default:
        *out_exit = 1;
        return STFS_ERR_CORRUPT;       /* 算不出来 / 写了没落 / 校验不过 */
    }
}
/* ---------------------------------------------------------------- 入口 */

int main(int argc, char **argv)
{
    const char *img = NULL;
    const char *label = "StFS-VOL";
    uint64_t start = MK_DEFAULT_START_LBA;
    uint64_t count = MK_DEFAULT_COUNT;
    uint32_t cluster = MK_DEFAULT_CLUSTER;
    int whole_disk = 0;
    int single = 0;
    int do_zero = 0;
    int do_verify = 1;
    int explicit_count = 0;
    int explicit_start = 0;   /* --start-lba 是否**显式**给过（GPT 定位要求它） */
    int probe_only = 0;
    int verify_only = 0;
    int identify_only = 0;
    int resume = 0;                   /* --resume：半格式化补全（1a） */
    int dry_run = 0;                  /* --dry-run：只判定不写（补全的负对照） */
    /*
     * S2（SSD 小优化）：格式化前对"即将被覆盖的那一段"发一次 discard。
     * 默认 = **开**（设备报告支持时才真发）；`--no-discard` ⇒ 关（一个 discard IOCTL 都不发）。
     * 语义与默认值只在 `stfs_phys_discard_flag_parse()` 里写一次，这里拿到的是结论。
     */
    uint32_t discard_enabled = 1u;
    int allow_stfs_part = 0;
    int overwrite_ack = 0;   /* --i-know-this-overwrites-existing-volume：覆盖已有 StFS 卷的二次确认 */
    int range_only = 0;               /* --range-only: range-scoped opt-in (default OFF) */          /* --allow-stfs-partition：判据⑥ opt-in 放宽（默认关） */
    int disk_no = -1;                 /* -1 = 未指定（镜像模式） */
    const char *expect_serial = NULL; /* --expect-serial：物理盘身份硬闸 */
    const char *expect_model = NULL;  /* --expect-model：型号逐字节硬闸（与序列号构成双身份） */
    int erase_ack = 0;                /* --i-know-this-erases-the-disk：破坏性双确认的后一半 */
    const char *selftest_image = NULL;
    const char *selftest_identity = NULL;
    const char *medium_label = NULL;
    uint64_t disk_sectors = 0u;
    d0_format_result_t res;
    mk_medium_t medium;
    mk_vol_t v;
    stfs_status_t rc;
    stfs_phys_identity_t phys_id;
    stfs_phys_verdict_t vd;
    int i;
    int bad = 0;
    /* 真盘护栏第二道防线②：分区表（LBA[0,34)）操作前摘要 + 是否启用前后比对。 */
    uint8_t ptbl_before[32];
    int ptbl_guard_on = 0;
int table_gpt = 0;
    int gpt_legacy_stfs = 0;          /* --gpt-type stfs：显式 legacy 私有 StFS GUID；默认 MS basic data */
    int no_mbr = 0;                   /* --no-mbr：superfloppy（整盘即卷，不写分区表） */

    memset(&medium, 0, sizeof(medium));
    memset(&phys_id, 0, sizeof(phys_id));

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--whole-disk") == 0) {
            whole_disk = 1;
        } else if (strcmp(argv[i], "--partition") == 0) {
            single = 1;
        } else if (strcmp(argv[i], "--table") == 0 && i + 1 < argc) {
        i += 1;
        if (strcmp(argv[i], "gpt") == 0) {
            table_gpt = 1;
        } else if (strcmp(argv[i], "mbr") == 0) {
            table_gpt = 0;
        } else {
            fprintf(stderr, "--table 只接受 mbr|gpt（给的是 %s）\n", argv[i]);
            return 2;
        }
    } else if (strcmp(argv[i], "--gpt-type") == 0 && i + 1 < argc) {
        /* 默认 basic data GUID；显式 --gpt-type stfs 选 legacy 私有 StFS GUID（兼容/测试）。 */
        i += 1;
        if (strcmp(argv[i], "basic") == 0) {
            gpt_legacy_stfs = 0;
        } else if (strcmp(argv[i], "stfs") == 0) {
            gpt_legacy_stfs = 1;
        } else {
            fprintf(stderr, "--gpt-type 只接受 basic|stfs（给的是 %s）\n", argv[i]);
            return 2;
        }
    } else if (strcmp(argv[i], "--no-mbr") == 0) {
            no_mbr = 1;
        } else if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
            img = argv[++i];
        } else if (strcmp(argv[i], "--disk") == 0 && i + 1 < argc) {
            disk_no = (int)mk_parse_u64(argv[++i]);
        } else if (strcmp(argv[i], "--expect-serial") == 0 && i + 1 < argc) {
            expect_serial = argv[++i];
        } else if (strcmp(argv[i], "--expect-model") == 0 && i + 1 < argc) {
            expect_model = argv[++i];
        } else if (strcmp(argv[i], "--i-know-this-erases-the-disk") == 0) {
            erase_ack = 1;
        } else if (strcmp(argv[i], "--identify-only") == 0) {
            identify_only = 1;
        } else if (strcmp(argv[i], "--allow-stfs-partition") == 0) {
            allow_stfs_part = 1;      /* opt-in：接受"盘上只有合法 StFS MBR 分区" */
        } else if (strcmp(argv[i], "--i-know-this-overwrites-existing-volume") == 0) {
            overwrite_ack = 1;        /* 覆盖已有 StFS 卷的二次确认（与 --allow-stfs-partition 配用） */
        } else if (strcmp(argv[i], "--range-only") == 0) {
            range_only = 1;           /* range-scoped opt-in: format strictly inside
                                       * [--start-lba, +--count-sectors); never touch the
                                       * partition table (system layout via ioctl) */
        } else if (strcmp(argv[i], "--start-lba") == 0 && i + 1 < argc) {
            start = mk_parse_u64(argv[++i]);
            explicit_start = 1;
        } else if (strcmp(argv[i], "--count-sectors") == 0 && i + 1 < argc) {
            count = mk_parse_u64(argv[++i]);
            explicit_count = 1;
        } else if (strcmp(argv[i], "--cluster") == 0 && i + 1 < argc) {
            cluster = (uint32_t)mk_parse_u64(argv[++i]);
        } else if (strcmp(argv[i], "--label") == 0 && i + 1 < argc) {
            label = argv[++i];
        } else if (strcmp(argv[i], "--zero") == 0) {
            do_zero = 1;
        } else if (strcmp(argv[i], "--verify") == 0) {
            do_verify = 1;
        } else if (strcmp(argv[i], "--no-verify") == 0) {
            do_verify = 0;
        } else if (strcmp(argv[i], "--no-discard") == 0) {
            /* 只负责"**接受**这个参数"；开关语义（默认开、出现即关）由下面的
               `stfs_phys_discard_flag_parse()` 一处判定，避免默认值写两遍。 */
        } else if (strcmp(argv[i], "--probe-only") == 0) {
            probe_only = 1;
        } else if (strcmp(argv[i], "--verify-only") == 0) {
            verify_only = 1;
        } else if (strcmp(argv[i], "--resume") == 0) {
            resume = 1;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = 1;
        } else if (strcmp(argv[i], "--selftest-image") == 0 && i + 1 < argc) {
            selftest_image = argv[++i];
        } else if (strcmp(argv[i], "--selftest-identity") == 0 && i + 1 < argc) {
            selftest_identity = argv[++i];
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            mk_usage();
            return 2;
        }
    }

    /* S2：`--no-discard` 的解析（纯函数，不碰设备）。默认 **开**。 */
    (void)stfs_phys_discard_flag_parse(argc, (const char *const *)argv, &discard_enabled);

    /* ---------------- 参数自洽性（一律**先拒**，不"尽力而为"） ---------------- */
    /* ★--image / --selftest-image 必须是**常规文件**：设备/卷前缀一律拒。
     *   否则 `--image "\\.\PhysicalDriveN"` 会走 is_phys==0 分支，绕过全部真机护栏。 */
    if (img != NULL && stfs_phys_path_is_device_like(img) != 0) {
        fprintf(stderr, "已拒绝：--image 指向的是设备/卷而非镜像文件（%s）—— "
                        "真盘请用 --disk N + 序列号/型号/双确认护栏\n", img);
        return 4;
    }
    if (selftest_image != NULL && stfs_phys_path_is_device_like(selftest_image) != 0) {
        fprintf(stderr, "已拒绝：--selftest-image 指向的是设备/卷而非镜像文件（%s）\n",
                selftest_image);
        return 4;
    }
    if ((img == NULL) == (disk_no < 0)) {
        fprintf(stderr, "介质必须**二选一**：--image IMG（镜像文件）"
                        "或 --disk N（物理盘；N 由操作者**显式**给出，**没有自动挑盘**）\n");
        mk_usage();
        return 2;
    }
    if (identify_only != 0) {
        /* **零写核身**是独立子命令：不参与整盘/单分区模式，也不与任何写子命令同用。 */
        if (disk_no < 0) {
            fprintf(stderr, "--identify-only 只用于 --disk N（它读的是物理盘身份）\n");
            return 2;
        }
        if (whole_disk != 0 || single != 0 || probe_only != 0 || verify_only != 0) {
            fprintf(stderr, "--identify-only 是**独立零写**子命令："
                            "不与 --whole-disk / --partition / --probe-only / --verify-only 同用\n");
            return 2;
        }
    } else {
        if ((whole_disk + single) != 1) {
            mk_usage();
            return 2;
        }
        /*
         * --no-mbr（superfloppy）：整盘即卷、不写任何分区表。
         * 为什么存在：Windows 存储栈只对**它认得的分区类型**自动建卷并分配盘符。本 FS 的
         * MBR 类型 0x7F 是 fs-api-design 里的自定义值（不允许为了通过测试改成 0x07/0x0C），
         * 于是在真实 Win11 上 Get-Partition 拿不到卷、盘符分不出来，后续 mount/rename 全红。
         * 无分区表的整盘卷与 U 盘/软盘同形（Windows 认作 basic volume 必然给盘符），
         * 而卷内布局正好从物理 LBA0 起 —— 即 stfs_use 的 start_lba == 0 语义。
         * 注意：这只是**介质布局**的选择，不是放宽任何判据；A4 的 Windows 自建分区（0x07）
         * 路径仍按原样走，绝不允许回退到 Disk 0。
         */
        if (no_mbr != 0) {
            if (whole_disk == 0) {
                fprintf(stderr, "--no-mbr 只与 --whole-disk 同用（单分区模式谈不上面分区表）\n");
                return 2;
            }
            if (table_gpt != 0) {
                fprintf(stderr, "--no-mbr 与 --table gpt 冲突（superfloppy 没有分区表）\n");
                return 2;
            }
            if (explicit_count == 0) {
                fprintf(stderr, "--no-mbr 要求显式 --count-sectors（默认 64MiB 会把整盘卷做小）\n");
                return 2;
            }
            start = 0u;
        }
        if (resume != 0 && single == 0) {
            fprintf(stderr, "--resume 只与 --partition 同用"
                            "（它补的是一个**已存在**的 StFS 分区，不写分区表）\n");
            return 2;
        }
        if (resume != 0 && (probe_only != 0 || verify_only != 0)) {
            fprintf(stderr, "--resume 不与 --probe-only / --verify-only 同用"
                            "（前两者零写/只读，补全是写）\n");
            return 2;
        }
        if (dry_run != 0 && resume == 0) {
            fprintf(stderr, "--dry-run 只与 --resume 同用（补全的负对照：只判定、零写）\n");
            return 2;
        }
        if (verify_only != 0 && single == 0) {
            fprintf(stderr, "--verify-only 只与 --partition 同用"
                            "（它定位盘上**已存在**的 StFS 分区并只读校验）\n");
            return 2;
        }
        /* `--partition --table gpt`：按 GPT 分区项**完全匹配**定位 ⇒ 两个数都必须显式给。
         * 为什么不允许默认值：默认 --start-lba 2048 与"Windows 建的 GPT 分区"（通常 32768 起）
         * 不可能对上；拿默认值去"匹配"等于把定位退化成猜。 */
        if (single != 0 && table_gpt != 0 && verify_only == 0 &&
            (explicit_start == 0 || explicit_count == 0)) {
            fprintf(stderr,
                    "--partition --table gpt 要求**显式** --start-lba 与 --count-sectors：\n"
                    "  定位按 GPT 分区项的 start/count **完全匹配**，命令行不得依赖默认值。\n"
                    "  例：--partition --table gpt --image IMG --start-lba 32768 --count-sectors 278400\n");
            return 2;
        }
        if (probe_only != 0 && (single != 0 || verify_only != 0)) {
            fprintf(stderr, "--probe-only 只用于整盘（--whole-disk），且不与 --verify-only 同用\n");
            return 2;
        }
        if (probe_only != 0 && disk_no < 0) {
            fprintf(stderr, "--probe-only 只用于 --disk N（镜像路径不打魔数）\n");
            return 2;
        }
        /* --range-only：允许在物理盘上**只格式化指定范围**（装进已有分区/未分配段）。
         * 范围护栏走 stfs_phys_guard_range()，依据**系统接口**给出的分区布局（MBR/GPT 同源），
         * 且绝不触碰分区表（头 34 个 + 末 33 个 LBA）。未给该开关时**行为与今天一字不差**。 */
        /* ★ 红线（`不留坑清单.md:110-113,136`）：`--whole-disk` 与 `--range-only` **自相矛盾**，必须明确拒：
         *   · `--whole-disk` 从**物理 LBA0** 起写整盘（含 `stfs_phys_probe_magic()` 的 LBA0 魔数打点）；
         *   · `--range-only` 只格式化**授权范围**，且**禁止一切盘首写**（绝不触碰头 34 / 末 33 个 LBA），
         *     其 `STFS_PHYS_ALLOW_RANGE` 结论自述"**本模式不打魔数探针，不写 LBA0**"
         *     （`stfs_physdisk.c` 的 `stfs_phys_verdict_why()`）。
         * 二者同用时绝不允许"其中一方悄悄失效"（原先此处是个**空 if** ⇒ 实测 `--whole-disk --range-only`
         * 会照样走到 guard 与探针）。故在此**最窄一处**直接拒绝，不给探针留下到达 LBA0 的机会。 */
        if (whole_disk != 0 && range_only != 0) {
            fprintf(stderr,
                    "--whole-disk 与 --range-only **冲突**，不可同用：\n"
                    "  · --whole-disk：从**物理 LBA0** 起写整盘，且会在 LBA0 打魔数（写路径自证）；\n"
                    "  · --range-only：只格式化**授权范围**，**禁止任何盘首写**（头 34 / 末 33 个 LBA 不碰），\n"
                    "    且该模式**不打魔数探针**（见 stfs_physdisk.c 的 ALLOW_RANGE 结论）。\n"
                    "  整盘首次上真设备：  --whole-disk --disk N --expect-serial <SN>\n"
                    "  只格式化授权范围：  --partition --range-only --start-lba A --count-sectors B\n");
            return 2;
        }
        /* **序列号硬闸必填**：凡是要碰物理盘的路径都必须显式给 SN（零写核身除外）。 */
        if (range_only != 0 && (start == 0u || explicit_count == 0 || count == 0u)) {
            fprintf(stderr, "--range-only requires explicit --start-lba A --count-sectors B\n");
            return 2;
        }
        if (disk_no >= 0 && expect_serial == NULL) {
            fprintf(stderr, "--disk N 必须配 --expect-serial <SN>（序列号硬闸：不一致即拒）。\n"
                            "先取 SN：d0_mkfs --disk N --identify-only，或 Get-Disk -Number N\n");
            return 2;
        }
        /* 破坏性三件套（与 tools/stfs_use 同口径，B5 真机前置）：凡是**会写盘**的 --disk 路径，
         * 除 --expect-serial 外还必须 ① --expect-model（型号逐字节）② 环境变量 STFS_DESTRUCTIVE_OK=1
         * ③ --i-know-this-erases-the-disk。只读的 --identify-only / --verify-only 不要求后两件；
         * --selftest-image 走的是**文件镜像**（不打开物理设备），同样不要求。
         * 理由：整盘格式化是不可逆操作，单靠序列号一个字符串挡不住"接错盘/换过盘"这种事故。 */
        if (disk_no >= 0 && identify_only == 0 && verify_only == 0 && selftest_image == NULL) {
            const char *dok = getenv("STFS_DESTRUCTIVE_OK");

            if (expect_model == NULL) {
                fprintf(stderr, "--disk N 写入必须配 --expect-model <MODEL>（型号逐字节比对，双身份）。\n"
                                "先取型号：d0_mkfs --disk N --identify-only（看 model 一行）\n");
                return 2;
            }
            if (dok == NULL || strcmp(dok, "1") != 0) {
                fprintf(stderr, "拒写：破坏性操作需要环境变量 STFS_DESTRUCTIVE_OK=1（双确认的前一半）。\n");
                return 2;
            }
            if (erase_ack == 0) {
                fprintf(stderr, "拒写：破坏性操作需要 --i-know-this-erases-the-disk（双确认的后一半）。\n");
                return 2;
            }
        }
    }
    if (selftest_image != NULL && disk_no < 0) {
        fprintf(stderr, "--selftest-image 必须与 --disk 同用（自测走的是**物理盘那条路**）\n");
        return 2;
    }
    if (selftest_identity != NULL && selftest_image == NULL && identify_only == 0) {
        fprintf(stderr, "--selftest-identity 必须与 --selftest-image 同用"
                        "（--identify-only 例外：它不需要介质）\n");
        return 2;
    }

    /* ---------------- `--identify-only`：**零写**核身打印（先于一切写路径） ---------------- */
    if (identify_only != 0) {
        stfs_phys_identity_t id;

        memset(&id, 0, sizeof(id));
        id.partitions_ioctl = -1;
        id.partitions_bytes = -1;
        printf("identify-only: **零写核身**（只读打开；不打魔数、不写分区表、不格式化）\n");
        if (selftest_identity != NULL) {
            if (stfs_phys_identity_parse(selftest_identity, &id) != STFS_OK) {
                fprintf(stderr, "自测身份解析失败（格式："
                                "N|MODEL|SERIAL|SIZE_BYTES|PARTITIONS|ISBOOT|ISSYSTEM"
                                "|STFS_PARTS|PART_RANGES[|start:sectors]...）\n");
                return 2;
            }
            printf("identify-only: 身份为**注入值**（--selftest-identity），不是设备实测\n");
            stfs_phys_identity_dump("selftest", &id);
        } else {
            rc = stfs_phys_identify((uint32_t)disk_no, &id);
            if (rc != STFS_OK) {
                fprintf(stderr, "identify-only: 只读核身未取到身份（rc=%d）—— "
                                "**本步未写任何字节、未开可写句柄**（提权后重试）\n", (int)rc);
                return 4;
            }
            stfs_phys_identity_dump("physdisk", &id);
        }
        stfs_phys_expect_dump("expect", (uint32_t)disk_no, expect_serial);
        vd = (range_only != 0)
                 ? stfs_phys_guard_range(&id, (uint32_t)disk_no, expect_serial,
                                         start, count, 1u)
                 : stfs_phys_guard(&id, (uint32_t)disk_no, expect_serial,
                                   (uint32_t)allow_stfs_part);
        printf("guard: %s —— %s\n", stfs_phys_verdict_name(vd), stfs_phys_verdict_why(vd));
        if (expect_serial == NULL) {
            printf("identify-only: 未给 --expect-serial ⇒ **纯诊断**"
                   "（上面 guard 行的 DENY_SERIAL 是“没给期望值”的必然结果）；本步零写\n");
            printf("result: D0_MKFS_OK\n");
            return 0;
        }
        if (stfs_phys_verdict_is_allow(vd) == 0) {
            fprintf(stderr, "identify-only: 已给 --expect-serial ⇒ 按**硬闸**判定，"
                            "判据不中 ⇒ 中止（**本步未写任何字节**）\n");
            printf("result: D0_MKFS_PROBLEM\n");
            return 4;
        }
        printf("identify-only: 硬闸通过；**本步零写**（未做任何写入）\n");
        printf("result: D0_MKFS_OK\n");
        return 0;
    }

    /* ---------------- 介质选择 + 真盘护栏（**写任何字节之前**） ---------------- */
    if (disk_no >= 0) {
        /* ① 盘号**显式性**：**打开任何设备之前**就拒（未声明 / 越界）。 */
        vd = stfs_phys_disk_allowed((uint32_t)disk_no);
        if (vd != STFS_PHYS_ALLOW) {
            fprintf(stderr, "guard: %s —— %s\n", stfs_phys_verdict_name(vd),
                    stfs_phys_verdict_why(vd));
            fprintf(stderr, "guard: 盘号必须由 --disk N **显式**给出（0..%u）；"
                            "**绝不能碰** 宿主系统盘 SAMSUNG（C:）/ 工作盘 TOSHIBA（F:）"
                            "/ 伪装盘 faspeed\n",
                    (unsigned)STFS_PHYS_MAX_DISK);
            return 3;
        }
        /* ② 身份：真盘 = **只读**核身取实际值；自测 = 注入值（并大声标注）。 */
        if (selftest_image != NULL) {
            if (selftest_identity == NULL) {
                fprintf(stderr, "--selftest-image 必须配 --selftest-identity"
                                "（自测没有设备可问，身份必须显式给出）\n");
                return 2;
            }
            if (stfs_phys_identity_parse(selftest_identity, &phys_id) != STFS_OK) {
                fprintf(stderr, "自测身份解析失败（格式："
                            "N|MODEL|SERIAL|SIZE_BYTES|PARTITIONS|ISBOOT|ISSYSTEM"
                            "|STFS_PARTS|PART_RANGES[|start:sectors]...）\n");
                return 2;
            }
            medium.tag = "selftest";
            medium.path = selftest_image;
            medium.disk_no = (uint32_t)disk_no;
            medium.is_phys = 0;
            medium_label = selftest_image;
            printf("selftest: **自测模式**（介质 = 文件镜像 \"%s\"；本进程**不打开任何物理设备**）\n",
                   selftest_image);
            printf("selftest: 身份为**注入值**（--selftest-identity），不是设备实测\n");
        } else {
            rc = stfs_phys_identify((uint32_t)disk_no, &phys_id);
            if (rc != STFS_OK) {
                fprintf(stderr, "guard: 只读核身未取到身份（rc=%d）—— **立即中止**"
                                "（提权后重试；本步未写任何字节、未开可写句柄）\n", (int)rc);
                return 4;
            }
            medium.tag = "physdisk";
            medium.disk_no = (uint32_t)disk_no;
            medium.is_phys = 1;
            medium_label = "PhysicalDrive";
        }
        stfs_phys_identity_dump(medium.tag, &phys_id);
        stfs_phys_expect_dump("expect", (uint32_t)disk_no, expect_serial);
        if (expect_model != NULL && strcmp(expect_model, phys_id.model) != 0) {
            fprintf(stderr, "guard: **型号不匹配 ⇒ 立即中止**（--expect-model=\"%s\" vs 实测=\"%s\"；未写任何字节）\n",
                    expect_model, phys_id.model);
            return 4;
        }
        if (expect_model != NULL) { printf("guard: 型号硬闸通过（实测=\"%s\" == --expect-model）\n", phys_id.model); }
        /* ★覆盖已有 StFS 卷必须显式二次确认，并**让用户看见要毁掉的范围**。 */
        if (allow_stfs_part != 0 && overwrite_ack == 0) {
            uint32_t pi;

            fprintf(stderr, "拒绝：--allow-stfs-partition 会覆盖盘上**已有数据的 StFS 卷**；"
                            "已检出分区范围（前 %u 条）：\n", (unsigned)phys_id.part_ranges_count);
            for (pi = 0u; pi < phys_id.part_ranges_count; pi++) {
                fprintf(stderr, "  [%u] start=%llu count=%llu sectors\n", (unsigned)pi,
                        (unsigned long long)phys_id.part_ranges[pi].start_lba,
                        (unsigned long long)phys_id.part_ranges[pi].sectors);
            }
            fprintf(stderr, "确认要覆盖请加 --i-know-this-overwrites-existing-volume\n");
            return 2;
        }
        vd = (range_only != 0)
                 ? stfs_phys_guard_range(&phys_id, (uint32_t)disk_no, expect_serial,
                                         start, count, 1u)
                 : stfs_phys_guard(&phys_id, (uint32_t)disk_no, expect_serial,
                                   (uint32_t)allow_stfs_part);
        printf("guard: %s —— %s\n", stfs_phys_verdict_name(vd), stfs_phys_verdict_why(vd));
        if (stfs_phys_verdict_is_allow(vd) == 0) {
            fprintf(stderr, "guard: **判据不中 ⇒ 立即中止**（未开可写句柄、未写任何字节）\n");
            return 4;
        }
        printf("guard: 序列号硬闸通过（实测=\"%s\" == --expect-serial）\n", phys_id.serial);
    } else {
        medium.tag = "image";
        medium.path = img;
        medium.is_phys = 0;
        medium_label = img;
    }

    /* ---------------- `--verify-only`：**只读**挂载校验（两种介质同一实现） ----------------
     * 必须放在介质分派之后、**任何写路径之前**：它不写任何字节（连魔数打点都不做），
     * 因此对镜像文件也**绝不能**落到格式化分支去（否则"只读"名义下会写介质）。 */
    if (resume != 0) {
        int rex = 1;

        printf("resume: 半格式化补全（%s；分区按盘上真实分区表定位）\n",
               (dry_run != 0) ? "**dry-run：只判定、零写**" : "写模式");
        (void)mk_resume_only(&medium, cluster, table_gpt, explicit_start, start, dry_run,
                             &rex);
        printf("result: %s\n",
               (rex == 0) ? "D0_MKFS_OK"
                          : ((rex == 5) ? "D0_MKFS_BLOCKED"
                                        : ((rex == 6) ? "D0_MKFS_NOT_SUPPORTED"
                                                      : "D0_MKFS_PROBLEM")));
        return rex;
    }

    if (verify_only != 0) {
        printf("verify-only: **只读挂载校验**（本步不写任何字节；跳过魔数打点）\n");
        rc = mk_verify_only(&medium, cluster, table_gpt, explicit_start, start);
        if (disk_no >= 0 && medium.is_phys == 0) {
            printf("selftest: **本结果仅文件镜像等价验证**；真盘写入未执行\n");
        }
        printf("result: %s\n", (rc == STFS_OK) ? "D0_MKFS_OK" : "D0_MKFS_PROBLEM");
        return (rc == STFS_OK) ? 0 : 1;
    }

    /* ---------------- 打开底层介质 → 容量 → 魔数打点 → 装配 ---------------- */
    memset(&v, 0, sizeof(v));
    v.cluster_size = cluster;
    rc = mk_open_base(&v, &medium);
    /* ★TOCTOU：identify(裸盘) → open(写句柄) 之间盘号可能被复用 ⇒ open 后**全量重核**身份。 */
    if (rc == STFS_OK && medium.is_phys != 0u) {
        stfs_phys_identity_t id2;
        stfs_status_t irc;

        memset(&id2, 0, sizeof(id2));
        irc = stfs_phys_identify((uint32_t)disk_no, &id2);
        if (irc != STFS_OK || stfs_phys_identity_same(&phys_id, &id2) == 0) {
            fprintf(stderr, "TOCTOU：open 后身份与核身时不一致 ⇒ 中止（serial/model/size/boot/system；"
                            "**未写任何字节**）\n");
            mk_release(&v);
            return 4;
        }
        printf("guard: open 后身份全量复核一致（serial/model/size/sector/boot/system）\n");
    }
    if (rc != STFS_OK) {
        mk_release(&v);
        return 1;
    }
    {
        uint64_t cap = 0u;
        if (v.base.capacity_sectors(&v.base, &cap) == STFS_OK) {
            disk_sectors = cap;
        }
    }
    printf("image: %s sectors=%llu (%.1f MiB) cluster=%u mode=%s\n", medium_label,
           (unsigned long long)disk_sectors,
           (double)disk_sectors * (double)STFS_ST_SECTOR_BYTES / (1024.0 * 1024.0),
           (unsigned)cluster, whole_disk ? "whole-disk" : "partition");
    if (disk_no >= 0) {
        printf("media: %s disk=%d magic=\"%s\"\n",
               (medium.is_phys != 0) ? "PHYSICAL(真盘整设备，\\\\.\\PhysicalDrive)"
                                     : "SELFTEST(文件镜像等价验证)",
               disk_no, STFS_PHYS_PROBE_MAGIC);
    }

    /* 显式 `--count-sectors 0` ⇒ 用满剩余（便于"整盘首次上真设备"）：实际值一律打印。 */
    if (count == 0u) {
        if (whole_disk == 0) {
            fprintf(stderr, "--count-sectors 0（用满剩余）只适用于 --whole-disk\n");
            mk_release(&v);
            return 1;
        }
        if (disk_sectors <= start) {
            fprintf(stderr, "介质太小：start_lba=%llu >= 容量 %llu 扇区\n",
                    (unsigned long long)start, (unsigned long long)disk_sectors);
            mk_release(&v);
            return 1;
        }
        if (table_gpt != 0) {
            /* H-35：GPT 尾部有备份条目数组 + 备份表头，"用满剩余"必须按 **GPT 可用区**
             *   [first_usable, last_usable] 收敛，否则算到盘尾会被 mk_write_gpt 的
             *   「越出 GPT 可用区」硬拒。几何取自 D0 唯一推导点（同 mk_write_gpt：
             *   总 LBA/可用区按设备 LBA 表达，CLI 的 start/count 按 512 B 扇区表达）。 */
            d0_gpt_layout_t lay;
            stfs_status_t grc;
            uint32_t mul;
            uint64_t total_dev, start_dev;

            if (v.device_block_size < STFS_ST_SECTOR_BYTES ||
                (v.device_block_size % (uint32_t)STFS_ST_SECTOR_BYTES) != 0u) {
                fprintf(stderr, "GPT 可用区推导失败：设备块 %u B 不可用（要求 ≥512 且为 512 的整数倍）\n",
                        (unsigned)v.device_block_size);
                mk_release(&v);
                return 1;
            }
            mul = v.device_block_size / (uint32_t)STFS_ST_SECTOR_BYTES;
            if ((disk_sectors % (uint64_t)mul) != 0u || (start % (uint64_t)mul) != 0u) {
                fprintf(stderr, "GPT 可用区推导失败：容量/起始不是设备块 %u B 的整数倍（start=%llu sectors=%llu）\n",
                        (unsigned)v.device_block_size, (unsigned long long)start,
                        (unsigned long long)disk_sectors);
                mk_release(&v);
                return 1;
            }
            total_dev = disk_sectors / (uint64_t)mul;
            start_dev = start / (uint64_t)mul;
            memset(&lay, 0, sizeof(lay));
            grc = d0_geometry_gpt_layout_bs(total_dev, 0u, v.device_block_size, &lay);
            if (grc != STFS_OK) {
                fprintf(stderr, "GPT 可用区推导失败（%d）：total_dev=%llu 块=%u B\n",
                        (int)grc, (unsigned long long)total_dev, (unsigned)v.device_block_size);
                mk_release(&v);
                return 1;
            }
            if (start_dev < lay.usable.first_usable_lba || start_dev > lay.usable.last_usable_lba) {
                fprintf(stderr, "起始 LBA %llu（设备 LBA %llu）不在 GPT 可用区 [%llu,%llu] 内\n",
                        (unsigned long long)start, (unsigned long long)start_dev,
                        (unsigned long long)lay.usable.first_usable_lba,
                        (unsigned long long)lay.usable.last_usable_lba);
                mk_release(&v);
                return 1;
            }
            count = (lay.usable.last_usable_lba - start_dev + 1u) * (uint64_t)mul;
            printf("count: --count-sectors 0 --table gpt ⇒ 用满 GPT 可用区 [%llu,%llu]（设备 LBA）"
                   "⇒ %llu 扇区（%.1f GiB）\n",
                   (unsigned long long)lay.usable.first_usable_lba,
                   (unsigned long long)lay.usable.last_usable_lba,
                   (unsigned long long)count,
                   (double)count * (double)STFS_ST_SECTOR_BYTES / (1024.0 * 1024.0 * 1024.0));
        } else {
            count = disk_sectors - start;
            printf("count: --count-sectors 0 ⇒ 用满剩余 %llu 扇区（%.1f GiB）\n",
                   (unsigned long long)count,
                   (double)count * (double)STFS_ST_SECTOR_BYTES / (1024.0 * 1024.0 * 1024.0));
        }
    }

    /* **第三道护栏**：写前魔数打点 + 读回比对（只在 `--disk` 模式做：
     * `--image` 是原有路径，行为逐字节不变 ⇒ 不往镜像 LBA0 打点）。 */
    if (disk_no >= 0) {
        /* ★ 红线（不留坑清单 §H/§H.1）：魔数打点**只允许**在**整盘模式且非范围模式**下做。
         * 单分区 / 范围模式**绝不打点** —— 偏移视图未建成时 probe 会落到**物理 LBA0**
         * （= 保护性 MBR 引导区），2026-09-29 真盘事故（重启后盘符丢失）即由此而来。
         * 范围模式的安全性由**范围护栏**证明（范围完整落在同一分区/未分配段内），无需写盘自证。
         * ★ **双保险**：`--whole-disk --range-only` 已在参数自洽性检查里被明确拒；
         *   这里再显式要求 `range_only == 0` —— 即便那处判定被误删，探针也**不可能**落到 LBA0。 */
        if (whole_disk != 0 && range_only == 0) {
            rc = stfs_phys_probe_magic(&v.base, STFS_SAFEPATH_IO_TIMEOUT_MS);
        } else {
            rc = STFS_OK;   /* 未打点：显式置位，别沿用上一次调用的残留值 */
            printf("probe: **skip** (partition/range mode: no magic probe; range guard already proves the range is inside one partition or unallocated space; LBA0 untouched)\n");
        }
        if (rc != STFS_OK) {
            fprintf(stderr, "guard: **魔数打点未通过 ⇒ 立即中止**（未写分区表、未格式化）\n");
            mk_release(&v);
            printf("result: D0_MKFS_PROBLEM\n");
            return 1;
        }
        if (probe_only != 0) {
            printf("probe-only: 核身 + 魔数打点均通过；按要求停止"
                   "（**未写分区表、未格式化**）\n");
            mk_release(&v);
            printf("result: D0_MKFS_OK\n");
            return 0;
        }
    }

    rc = mk_attach_offset(&v, start, count);
    if (rc != STFS_OK) {
        mk_release(&v);
        return 1;
    }
    /*
     * 真盘护栏第二道防线①：视图内读回自证（写任何字节之前）。
     * 偏移视图建成后立即读"视图 LBA0"与"物理 LBA0"逐字节比对：完全相同 ⇒ 视图可能
     * 仍指向物理 LBA0（偏移未生效，正是 2026-09-29 事故的机制）⇒ 一个字节都不写。
     */
    if (disk_no >= 0) {
        rc = stfs_phys_view_selfcheck(&v.base, &v.dev, STFS_SAFEPATH_IO_TIMEOUT_MS);
        if (rc != STFS_OK) {
            fprintf(stderr, "guard: **视图内读回自证未通过 ⇒ 立即中止**"
                            "（未写分区表、未格式化）\n");
            mk_release(&v);
            printf("result: D0_MKFS_PROBLEM\n");
            return 1;
        }
    }
    rc = mk_alloc_scratch(&v);
    if (rc != STFS_OK) {
        mk_release(&v);
        return 1;
    }

    /*
     * 真盘护栏第二道防线②（操作前）：分区表保护区 LBA[0,34)（MBR 0 + GPT 1..33）摘要。
     * 只在**不重写分区表**的单分区 / 范围模式做（--whole-disk 会**有意**重写 MBR，
     * 不适用"前后必须一致"）。此刻还没写任何字节。
     */
    if (disk_no >= 0 && single) {
        rc = stfs_phys_parttable_sha256(&v.base, STFS_SAFEPATH_IO_TIMEOUT_MS, ptbl_before);
        if (rc != STFS_OK) {
            fprintf(stderr, "parttable-sha256: **操作前读分区表失败（rc=%d）⇒ 立即中止**"
                            "（未写任何字节）\n", (int)rc);
            mk_release(&v);
            printf("result: D0_MKFS_PROBLEM\n");
            return 1;
        }
        ptbl_guard_on = 1;
    }

    if (single) {
        /* 单分区模式：分区从**镜像里**找（D0 的解析器），--count-sectors 可覆盖。 */
        uint64_t s = 0u, c = 0u;
        if (range_only != 0) {
            /* 介质已按 --start-lba 做偏移包装 ⇒ 视图内偏移为 0；长度取显式 --count-sectors。
             * **绝不**回落到 0 长度：那会让写入失去边界。 */
            s = 0u;
            c = count;
        }
        /* 范围模式：位置由操作者显式给出 ⇒ **绝不按分区表定位**（也就不读/不写分区表）。
     * 非范围模式（含 GPT 盘）保持原样：由 mk_find_partition 按 MBR 定位并拒绝 GPT。
     * `--table gpt`：改走**GPT 定位**（含主/备/CRC/完全匹配/可用区全部 fail-closed）。 */
        if (range_only != 0) {
            rc = STFS_OK;
        } else if (table_gpt != 0) {
            mk_gpt_locate_io_t lio;

            lio.dev = &v.base;
            lio.device_block_size = v.device_block_size;
            lio.io_timeout_ms = mk_io_timeout_ms();
            rc = mk_find_partition_gpt(&lio, disk_sectors, start, count, explicit_count, &s, &c);
        } else {
            rc = mk_find_partition(&v, &s, &c, 0u);
        }
        if (rc != STFS_OK) {
            mk_release(&v);
            return 1;
        }
        if (start != s) {
            printf("part: 镜像声明 start_lba=%llu（命令行给的是 %llu，按镜像为准）\n",
                   (unsigned long long)s, (unsigned long long)start);
        }
        start = s;
        if (!explicit_count) {
            count = c;
        }
    } else {
        uint64_t need = start + count;

        if (no_mbr != 0) {
            /* superfloppy：整盘就是一个基本卷，不写 MBR/GPT。
             * Windows 见不到分区表 ⇒ 把整盘当 basic volume 并分配盘符；卷内文件系统
             * 从物理 LBA0 起，正好匹配 stfs_use 的 start_lba == 0。 */
            if (need > disk_sectors) {
                fprintf(stderr, "介质太小：need=%llu 扇区，have=%llu 扇区"
                                "（缺口 %llu 扇区；镜像文件先建/扩容）\n",
                        (unsigned long long)need, (unsigned long long)disk_sectors,
                        (unsigned long long)(need - disk_sectors));
                mk_release(&v);
                return 1;
            }
            printf("partition-table: none (superfloppy: whole medium is the volume, "
                   "no MBR/GPT; Windows mounts it as a basic volume and assigns a drive letter)\n");
        } else {
            if (need > disk_sectors) {
                fprintf(stderr, "介质太小：need=%llu 扇区，have=%llu 扇区"
                                "（缺口 %llu 扇区；镜像文件先建/扩容；物理盘请缩小 --count-sectors）\n",
                        (unsigned long long)need, (unsigned long long)disk_sectors,
                        (unsigned long long)(need - disk_sectors));
                mk_release(&v);
                return 1;
            }
            rc = (table_gpt != 0)
                     ? mk_write_gpt(&v, start, count, disk_sectors, label, gpt_legacy_stfs)
                     : mk_write_mbr(&v, start, count, disk_sectors);
            if (rc != STFS_OK) {
                mk_release(&v);
                return 1;
            }
        }

    }
    v.part_start_lba = start;
    v.part_sectors = count;

    /*
     * S2（SSD 小优化）：格式化前的**整段 discard**（等价 `blkdiscard` 这一段）。
     *
     * 位置是刻意选的，三条理由逐条写明：
     *   ① **在一切身份判据之后**（含魔数打点读回）——判据没过之前一个字节都不碰；
     *   ② **在写 MBR / 清零 / 格式化之前**——把"这一段以前用过的块"一次性告诉设备，
     *      省掉 FTL 的内部搬迁（这正是"格式化时丢"的意义）；
     *   ③ 范围 = `[start, start + count)`，即**即将被覆盖的那一段**，
     *      **不是"整块物理盘"** ⇒ 绝不可能连带丢掉别的分区。
     *
     * 降级（缺一不可）：`--no-discard` ⇒ 一个 IOCTL 都不发；文件镜像 ⇒ 无 discard 概念；
     * 设备不报 `TrimEnabled` / 查询失败 ⇒ **空操作**，格式化照常（**绝不中断**）。
     * 与 `--zero` 的关系：`--zero` 会把这一段每个字节都重写一遍，此时 discard 是白丢
     * （但无害）——真正的收益在"只写元数据"的常规格式化上。
     */
    if (discard_enabled == 0u) {
        printf("discard: 已按 --no-discard 关闭 ⇒ **一个 discard IOCTL 都不发**\n");
    } else if (medium.is_phys == 0) {
        printf("discard: 文件镜像无 discard 概念 ⇒ 跳过（行为与未接 S2 逐字相同）\n");
    } else {
        uint32_t on = 0u;
        uint64_t secs = 0u;
        stfs_status_t drc = stfs_phys_enable_discard(&v.base, &on);

        if (drc != STFS_OK) {
            printf("discard: 能力探测不可用（rc=%d）⇒ **降级为空操作**，格式化照常\n", (int)drc);
        } else if (on == 0u) {
            printf("discard: 设备未报告 TrimEnabled ⇒ **降级为空操作**，格式化照常\n");
        } else {
            drc = stfs_phys_discard_range(&v.base, start, count, &secs);
            printf("discard: 格式化前整段 discard rc=%d 范围=[%llu, +%llu) 已丢=%llu 扇区\n",
                   (int)drc, (unsigned long long)start, (unsigned long long)count,
                   (unsigned long long)secs);
            if (drc != STFS_OK) {
                /* ★fail-closed：整段 discard 失败 = 未能确认旧数据不可恢复；
                 *   破坏性操作不许“打印一行然后照常覆盖”。确需跳过请显式 --no-discard。 */
                fprintf(stderr, "discard 失败 rc=%d ⇒ 中止（未写任何数据）；"
                                "若确认可跳过请加 --no-discard 重跑\n", (int)drc);
                mk_release(&v);
                return 1;
            }
        }
    }

    if (do_zero) {
        /* 只清**分区范围内**的字节（不碰分区表之外的宿主文件内容）。 */
        uint8_t *z = (uint8_t *)calloc(1u, 64u * 1024u);
        uint64_t lba = start;
        uint32_t step = 128u;   /* 64 KiB / 512 B */
        if (z == NULL) {
            mk_release(&v);
            return 1;
        }
        while (lba < start + count) {
            rc = mk_write_exact(&v.dev, lba, step, z, "清零分区范围");
            if (rc != STFS_OK) {
                fprintf(stderr, "清零失败 lba=%llu rc=%d\n", (unsigned long long)lba, (int)rc);
                free(z);
                mk_release(&v);
                return 1;
            }
            lba += step;
        }
        free(z);
        printf("zero: 分区范围已清零（%llu 扇区）\n", (unsigned long long)count);
    }

    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    rc = mk_format(&v, label, cluster, &res);
    if (rc != STFS_OK) {
        mk_release(&v);
        return 1;
    }
    printf("format: D0 rc=%d 40 rc=%d volume_sectors=%llu\n", (int)rc,
           (int)res.format_rc, (unsigned long long)res.volume_sectors);

    if (do_verify) {
        bad = mk_verify(&v);
    }

    /*
     * 真盘护栏第二道防线②（收尾）：操作后再取分区表保护区摘要，与操作前比对。
     * 打印两份摘要**前 16 位**（8 字节）；不等 ⇒ 分区表被改动 ⇒ fail-closed。
     */
    if (ptbl_guard_on != 0) {
        uint8_t ptbl_after[32];
        uint32_t pi;

        rc = stfs_phys_parttable_sha256(&v.base, STFS_SAFEPATH_IO_TIMEOUT_MS, ptbl_after);
        if (rc != STFS_OK) {
            fprintf(stderr, "parttable-sha256: **操作后读分区表失败（rc=%d）⇒ 立即中止**"
                            "（fail-closed）\n", (int)rc);
            bad = 1;
        } else {
            printf("parttable-sha256: before=");
            for (pi = 0u; pi < 8u; pi++) {
                printf("%02x", (unsigned)ptbl_before[pi]);
            }
            printf(" after=");
            for (pi = 0u; pi < 8u; pi++) {
                printf("%02x", (unsigned)ptbl_after[pi]);
            }
            printf("\n");
            if (memcmp(ptbl_before, ptbl_after, 32u) != 0) {
                fprintf(stderr, "parttable-sha256: **前后摘要不一致 ⇒ 分区表被改动，立即中止**"
                                "（fail-closed）\n");
                bad = 1;
            } else {
                printf("parttable-sha256: 前后一致（分区表未被改动）\n");
            }
        }
    }
    mk_release(&v);
    if (disk_no >= 0 && medium.is_phys == 0) {
        printf("selftest: **本结果仅文件镜像等价验证**；真盘写入未执行"
               "（需提权后按《真盘首用-runbook.md》执行）\n");
    }
    printf("result: %s\n", (bad == 0) ? "D0_MKFS_OK" : "D0_MKFS_PROBLEM");
    return (bad == 0) ? 0 : 1;
}