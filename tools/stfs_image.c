/*
 * stfs_image.c — 宿主侧镜像工具（L1：真实镜像文件上的端到端）
 * ============================================================================
 * 归属：`stoa-impl/tools/`（**共享工程工具**，归底层/统筹；不是任何一个开发包动作的交付面）。
 *
 * 它做什么：把"真实镜像文件"当成设备，跑自家的完整只读栈——
 *   20 的用户态文件设备 → 30 存储层（簇读写/几何就位）→ 40 元数据（格式化 / 只读挂载）
 *   → 50 日志层（从总账取根、直寻日志区、总账来源报告）。**一行库代码都不改**。
 *
 * 为什么需要它（就绪判断 L1，见 `StFS开发包/交接报告/虚拟机测试就绪判断.md`）：
 *   合练（`verify/joint/`）跑的是**内存夹具**；L1 把同一条链放到**真实文件**上，
 *   于是"格式化 → 只读挂载 → 读总账/表 → 定位日志树"在真实 IO 上成立，
 *   L2（QEMU+OVMF 跑 EFI 只读驱动）的风险面就只剩驱动与固件本身。
 *
 * 子命令：
 *   layout                     打印布局常量（供脚本取"主总账 LBA"等，避免脚本手抄）
 *   format  <img> [...]        把已存在的镜像文件格式化为 StFS 卷（可选写入内核载荷）
 *   info    <img> [--allow-degrade]
 *   verify  <img> [--allow-degrade]   同 info，但任一环节失败即退出码非 0
 *
 * 镜像文件**由宿主脚本创建/截断**（本工具不建文件：建文件属平台层职责，
 * 而"偏移/整盘分区表"要等 20 的平台包装支持 offset —— 见 tools/README.md 的决策记录）。
 *
 * 纪律：本工具是**宿主程序**，可以用 heap、可以 printf；
 *       但它调用的库（20/30/40/50）受"零分配/零阻塞/零断言"约束，本工具不替它们开口子。
 */

/* POSIX 特性宏必须早于任何系统头（与夹具同一条纪律；本工具只用到 time.h） */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "safepath.h"
#include "stfs_disk_layout.h"
#include "storage.h"
#include "stfs_storage_layout.h"
#include "meta.h"
#include "stfs_meta_layout.h"
#include "journal.h"
#include "stfs_journal_layout.h"
#include "stfs_fixture.h"   /* 只用它的常量与 GUID 转换（共享设施的唯一实现点） */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------------------------------------------------------- 常量 */

#define IMG_SECTOR            512u
#define IMG_DEFAULT_SECTORS   262144u   /* 128 MiB：与共用夹具同量级（≥ 最小分区 136832） */
#define IMG_DEFAULT_CLUSTER   4096u
/* 与共用夹具的 facts 取同值：这样"工具造的真实镜像"与"合练用的夹具"在布局上是同一形状，
 * 两边的断言可以互相参照（值本身来自 20 的布局头推导，见下面 format 里的注释） */
#define IMG_ROOT_LOG_CLUSTER      2u
#define IMG_CHECKPOINT_CLUSTER    1u
#define IMG_CROSSFILE_START       4u
#define IMG_CROSSFILE_CLUSTERS    8u
#define IMG_ROOT_LOG_CLUSTERS     8u
/* 2026-12-20（PROPOSAL §11.4 几何放大）：根日志条目区 1→4 簇（容量 264→~1080；
 *   降低 rollover 频率；log_clusters 仍是 8 簇不变，条目区 4 + 数据区 4）。 */
#define IMG_ROOT_LOG_ENTRY_CLUSTERS 4u
/* 内核载荷落在数据区内的一个**固定原始 LBA**（与夹具同址）。
 * ⚠️ 它按设计靠引导文件表自述；`INV-6` 要求分配器（70）**豁免内核文件**不得迁移/覆盖。 */
#define IMG_KERNEL_LBA        70000u
#define IMG_BMP_SLOTS         8u

/* ---------------------------------------------------------------- 宿主回调 */

typedef struct {
    stfs_cluster_t next;
    stfs_cluster_t limit;
} img_alloc_t;

static stfs_status_t img_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                        stfs_cluster_t *out_cluster)
{
    img_alloc_t *a = (img_alloc_t *)cookie;
    (void)purpose;
    if (a == NULL || out_cluster == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((uint64_t)a->next + (uint64_t)count > (uint64_t)a->limit) {
        return STFS_ERR_NO_SPACE;
    }
    *out_cluster = a->next;
    a->next = (stfs_cluster_t)(a->next + count);
    return STFS_OK;
}

/* 簇占用状态查询：本工具是**指针式（bump）分配器**（只有 next/limit）⇒ 按 bump 语义**精确推导**：
 * 已分配区间 [0, next) 为 USED，[next, limit) 为 FREE；越界 ⇒ INVALID_ARG（不猜）。 */
static stfs_status_t img_query_states(void *cookie, uint64_t first_cluster, uint32_t count,
                                      uint8_t *out_states)
{
    img_alloc_t *a = (img_alloc_t *)cookie;
    uint32_t i;

    if (a == NULL || out_states == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (first_cluster + (uint64_t)count > (uint64_t)a->limit) {
        return STFS_ERR_INVALID_ARG;   /* 越出卷范围：如实报错，不当成"空闲" */
    }
    for (i = 0u; i < count; i++) {
        out_states[i] = ((first_cluster + (uint64_t)i) < (uint64_t)a->next) ? 2u : 0u;
    }
    return STFS_OK;
}

static stfs_status_t img_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    (void)cookie;
    (void)cluster;
    (void)count;
    return STFS_OK;   /* 宿主工具的占位回收：本工具不长期持有卷 */
}

static int64_t img_now_ns(void *cookie)
{
    (void)cookie;
    /* FIX(2026-10-05)：原先用秒级 time(NULL) 打时间戳（注释曾称"秒级精度足够"），
       实测导致"同一秒内多次调用时间戳相同" ⇒ 凡要求严格递增的判据随机成败（闸门假红）。
       改为：墙钟基准 + 保证严格递增的 1 ms 步进。真时钟分辨率仍属宿主集成层（A0）的职责。 */
    static int64_t img_last = 0;
    int64_t t = (int64_t)time(NULL) * INT64_C(1000000000);
    if (t <= img_last) { t = img_last + INT64_C(1000000); }
    img_last = t;
    return t;
}

/* ---------------------------------------------------------------- 卷上下文 */

typedef struct {
    stfs_sp_user_ctx_t   uctx;
    stfs_sp_device_t     dev;
    stfs_handle_t        devh;
    stfs_safepath_v1_t   sp;

    uint8_t  *st_scratch;
    uint8_t  *bmp_words;
    uint8_t  *stage;
    uint8_t  *obj_scratch;
    uint8_t  *jscratch;

    uint32_t  cluster_size;
    uint32_t  payload_bytes;     /* cluster_size − 8（簇头 8 B） */
    uint64_t  sectors;

    img_alloc_t alloc;
    stfs_meta_context_t mctx;
    int       mounted;
    stfs_handle_t volume;
} img_t;

static void img_release(img_t *v)
{
    if (v->mounted) {
        (void)stfs_meta_volume_close(v->volume);
        v->mounted = 0;
    }
    free(v->st_scratch);
    free(v->bmp_words);
    free(v->stage);
    free(v->obj_scratch);
    free(v->jscratch);
    if (v->devh != 0) {
        (void)stfs_sp_user_close(v->devh);
        v->devh = 0;
    }
}

/** 打开镜像文件并装配 30/40 的上下文（**不挂载**）。 */
static stfs_status_t img_open(img_t *v, const char *path, uint32_t cluster_size)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint32_t i;
    stfs_status_t rc;

    memset(v, 0, sizeof(*v));
    v->cluster_size = (cluster_size != 0u) ? cluster_size : IMG_DEFAULT_CLUSTER;
    v->payload_bytes = v->cluster_size - 8u;

    rc = stfs_sp_user_open(path, &v->uctx, &v->dev, &v->devh);
    if (rc != STFS_OK) {
        fprintf(stderr, "打开镜像失败（%d）：%s\n", (int)rc, path);
        return rc;
    }
    v->sectors = v->uctx.capacity_sectors;
    if (v->sectors == 0u) {
        fprintf(stderr, "镜像容量未知（不是常规文件？）：%s\n", path);
        img_release(v);
        return STFS_ERR_INVALID_ARG;
    }

    rc = stfs_sp_get_safepath_v1(&v->sp);
    if (rc != STFS_OK) {
        img_release(v);
        return rc;
    }

    /* 调用方提供内存（库里零分配；宿主工具用 heap 是合法的） */
    v->st_scratch = (uint8_t *)malloc(v->cluster_size);
    v->bmp_words = (uint8_t *)malloc((size_t)IMG_BMP_SLOTS *
                                     STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->stage = (uint8_t *)malloc(STFS_META_STAGE_BYTES(v->payload_bytes));
    v->obj_scratch = (uint8_t *)malloc(STFS_META_OBJ_SCRATCH_BYTES(v->payload_bytes));
    v->jscratch = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(v->payload_bytes));
    if (v->st_scratch == NULL || v->bmp_words == NULL || v->stage == NULL ||
        v->obj_scratch == NULL || v->jscratch == NULL) {
        fprintf(stderr, "宿主内存不足\n");
        img_release(v);
        return STFS_ERR_NO_SPACE;
    }

    /* 分配器边界：用包 30 的**同一份**默认几何推导（工具不自算几何） */
    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    rc = stfs_st_geometry_default(v->sectors, v->cluster_size, &geo);
    if (rc != STFS_OK) {
        fprintf(stderr, "几何推导失败（%d）：分区过小或簇大小非法\n", (int)rc);
        img_release(v);
        return rc;
    }
    for (i = 0u; i < geo.segment_count; i++) {
        clusters += geo.segments[i].sectors / (v->cluster_size / IMG_SECTOR);
    }
    v->alloc.next = 1u;              /* 簇 0 是"无对象"哨兵 */
    v->alloc.limit = (stfs_cluster_t)clusters;

    /* —— 40 的上下文（与 40 测试里的 tvol_bind 同构）—— */
    memset(&v->mctx, 0, sizeof(v->mctx));
    v->mctx.struct_size = (uint32_t)sizeof(v->mctx);
    v->mctx.safepath = v->sp;
    v->mctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->mctx.storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    v->mctx.storage.safe.device = v->devh;
    v->mctx.storage.safe.cluster_size = v->cluster_size;
    v->mctx.storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    v->mctx.storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    v->mctx.storage.cluster_scratch = v->st_scratch;
    v->mctx.storage.cluster_scratch_bytes = v->cluster_size;
    v->mctx.storage.cache_memory = v->bmp_words;
    v->mctx.storage.cache_slots = IMG_BMP_SLOTS;
    v->mctx.storage.cache_bytes = (uint32_t)((uint64_t)IMG_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->mctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->mctx.storage.geometry.cluster_size = v->cluster_size;
    v->mctx.storage.geometry.segment_count = 0u;   /* 交给包 30 的唯一推导 */
    v->mctx.storage.partition_sectors = v->sectors;
    v->mctx.stage_memory = v->stage;
    v->mctx.stage_bytes = STFS_META_STAGE_BYTES(v->payload_bytes);
    v->mctx.obj_scratch = v->obj_scratch;
    v->mctx.obj_scratch_bytes = STFS_META_OBJ_SCRATCH_BYTES(v->payload_bytes);
    v->mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    v->mctx.host.cookie = &v->alloc;
    v->mctx.host.alloc_clusters = img_alloc_clusters;
    v->mctx.host.free_clusters = img_free_clusters;
    v->mctx.host.query_states = img_query_states;
    v->mctx.host.now_ns = img_now_ns;
    v->mctx.host.space_used = NULL;   /* "不知道"就留 NULL——不自称"零已用" */
    return STFS_OK;
}

/* ★SELFHEAL 2（task-212）阶段 4：修复 CLI 的 RW 挂载（mctx.flags 带 40 的 ATTR_MARK 门）。
 *   这是 40 内部位 STFS_META_OPEN_ATTR_MARK 的**产品消费者**（attr_mark 需要它才允许写
 *   vol_attrs）。attr_mark=1 时带位；否则按普通 RW 挂载。 */
static stfs_status_t img_mount_rw(img_t *v, stfs_volume_info_t *info, uint64_t flags,
                                  uint32_t attr_mark)
{
    stfs_volume_open_options_t opts;
    stfs_status_t rc;

    v->mctx.flags = (attr_mark != 0u) ? (uint32_t)STFS_META_OPEN_ATTR_MARK : 0u;
    v->mctx.storage.flags = 0u;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "stfs_image(repair)";
    opts.flags = flags;
    opts.cluster_size = 0u;          /* 按总账记载 */
    opts.features = 0u;
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    rc = stfs_meta_volume_open(&v->mctx, &opts, &v->volume, info);
    if (rc == STFS_OK) {
        v->mounted = 1;
    }
    return rc;
}

static stfs_status_t img_mount_readonly(img_t *v, stfs_volume_info_t *info,
                                        uint32_t allow_degrade)
{
    stfs_volume_open_options_t opts;
    uint32_t flags = STFS_MOUNT_READ_ONLY;
    stfs_status_t rc;

    v->mctx.flags = 0u;
    v->mctx.storage.flags = 0u;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "stfs_image(user-file)";
    if (allow_degrade) {
        flags |= STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY;
    }
    opts.flags = flags;
    opts.cluster_size = 0u;          /* 按总账记载 */
    opts.features = 0u;
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    rc = stfs_meta_volume_open(&v->mctx, &opts, &v->volume, info);
    if (rc == STFS_OK) {
        v->mounted = 1;
    }
    return rc;
}

/* ---------------------------------------------------------------- 子命令 */

static void usage(void)
{
    printf("stfs_image — 宿主侧镜像工具（L1：真实镜像上的端到端）\n"
           "用法：\n"
           "  stfs_image layout\n"
           "  stfs_image format <img> [--cluster K] [--label L] [--kernel FILE] [--no-journal]\n"
           "  stfs_image info   <img> [--allow-degrade]\n"
           "  stfs_image verify <img> [--allow-degrade]\n"
           "  stfs_image repair <img> [--fix]   修复引擎（SELFHEAL 阶段 4）：报告 / 修总账 / 脏位\n"
           "  stfs_image migrate <img>          旧卷迁移：总账扩展 v3(248)/v4(264) → v5(288)（离线；幂等）\n"
           "镜像是**已存在**的常规文件（由宿主脚本创建/截断）。\n");
}

static int cmd_layout(void)
{
    printf("layout: primary_ledger_lba=%llu\n",
           (unsigned long long)STFS_LAYOUT_LEDGER_PRIMARY_LBA);
    printf("layout: boot_table_lba=%llu\n", (unsigned long long)STFS_LAYOUT_BOOT_TABLE_LBA);
    printf("layout: secondary_align_sectors=%llu\n",
           (unsigned long long)STFS_LAYOUT_SECONDARY_ALIGN_SECTORS);
    printf("layout: min_partition_sectors=%llu\n",
           (unsigned long long)STFS_LAYOUT_MIN_PARTITION_SECTORS);
    printf("layout: ledger_sectors=%llu\n", (unsigned long long)STFS_LAYOUT_LEDGER_SECTORS);
    printf("layout: kernel_lba=%llu\n", (unsigned long long)IMG_KERNEL_LBA);
    printf("layout: default_image_sectors=%llu\n", (unsigned long long)IMG_DEFAULT_SECTORS);
    /* 供宿主脚本定位日志区头（负对照用）：魔数与偏移都来自 50 的格式头，脚本不自抄 */
    printf("layout: journal_head_magic=0x%08X\n", (unsigned)STFS_JOURNAL_HEAD_MAGIC);
    printf("layout: journal_head_prefix_bytes=%llu\n",
           (unsigned long long)STFS_JOURNAL_HEAD_PREFIX_BYTES);
    printf("layout: cluster_payload_bytes=%llu\n",
           (unsigned long long)STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(IMG_DEFAULT_CLUSTER));
    printf("layout: data_start_lba=%llu\n",
           (unsigned long long)STFS_STORAGE_DEFAULT_DATA_START_LBA);
    return 0;
}

/** 读一个文件到堆缓冲（宿主工具允许用 heap）。 */
static uint8_t *read_file(const char *path, size_t *out_bytes)
{
    FILE *f = fopen(path, "rb");
    uint8_t *buf;
    long n;

    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    n = ftell(f);
    if (n <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = (uint8_t *)malloc((size_t)n);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1u, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_bytes = (size_t)n;
    return buf;
}

/** 50 用：在真实镜像上打开日志层（root 显式给，故不依赖总账）。 */
static stfs_status_t img_journal_open(img_t *v, stfs_journal_context_t *jctx,
                                      stfs_cluster_t root, uint32_t allow_degrade,
                                      int with_meta)
{
    stfs_journal_open_options_t o;

    memset(jctx, 0, sizeof(*jctx));
    jctx->struct_size = (uint32_t)sizeof(*jctx);
    jctx->meta = with_meta ? &v->mctx : NULL;
    jctx->storage = v->mctx.storage;      /* 复用同一份存储配置（含 safe/scratch/cache） */
    jctx->scratch = v->jscratch;
    jctx->scratch_bytes = STFS_JOURNAL_SCRATCH_BYTES(v->payload_bytes);
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = v->cluster_size;
    o.root_cluster = root;
    o.consent_degrade = allow_degrade ? 1u : 0u;
    return stfs_journal_open(jctx, &o);
}

static int cmd_format(int argc, char **argv)
{
    img_t v;
    stfs_meta_format_request_t req;
    stfs_status_t rc;
    uint8_t *kernel = NULL;
    size_t kernel_bytes = 0;
    const char *img = argv[0];
    const char *label = "StFS-IMAGE";
    const char *kpath = NULL;
    uint32_t cluster = IMG_DEFAULT_CLUSTER;
    int with_journal = 1;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cluster") == 0 && i + 1 < argc) {
            cluster = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--label") == 0 && i + 1 < argc) {
            label = argv[++i];
        } else if (strcmp(argv[i], "--kernel") == 0 && i + 1 < argc) {
            kpath = argv[++i];
        } else if (strcmp(argv[i], "--no-journal") == 0) {
            with_journal = 0;
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            return 2;
        }
    }

    rc = img_open(&v, img, cluster);
    if (rc != STFS_OK) {
        return 1;
    }
    printf("image: %s  sectors=%llu (%llu MiB)  cluster=%u  payload=%u\n", img,
           (unsigned long long)v.sectors,
           (unsigned long long)(v.sectors * IMG_SECTOR / (1024u * 1024u)),
           (unsigned)v.cluster_size, (unsigned)v.payload_bytes);

    /* —— 内核载荷：按固定原始 LBA 直写（boot 表指向原始 LBA；分配器豁免是 INV-6）—— */
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = v.cluster_size;
    req.root_log_cluster = IMG_ROOT_LOG_CLUSTER;
    req.checkpoint_cluster = IMG_CHECKPOINT_CLUSTER;
    req.crossfile_start_cluster = IMG_CROSSFILE_START;
    req.crossfile_clusters = IMG_CROSSFILE_CLUSTERS;
    req.journal_total_bytes = 65536ull;
    req.vol_attrs = STFS_VOLATTR_HAS_SECONDARY_LEDGER;
    strncpy(req.label, label, sizeof(req.label) - 1u);
    {
        /* UUID / 时间源：L1 阶段的简易确定性派生（真随机与规范 UUID 生成留待 A0/L3）。
         * 但**分区标识 GUID 必须取 API 头的规范值**——写错的代价是真机/虚拟机里被误认。 */
        uint64_t seed = UINT64_C(0x5A5A12345678) ^ (v.sectors << 8) ^ (uint64_t)v.cluster_size;
        for (i = 0; i < 16; i++) {
            req.uuid[i] = (uint8_t)((seed >> ((i % 8) * 8)) ^ (uint8_t)(0x30 + i));
        }
    }
    stfs_fx_guid_to_bytes(req.fs_type_guid, STFS_GPT_TYPE_GUID);

    if (kpath != NULL) {
        uint32_t secs;
        uint32_t done = 0u, timed_out = 0u;

        kernel = read_file(kpath, &kernel_bytes);
        if (kernel == NULL || kernel_bytes == 0u) {
            fprintf(stderr, "读内核载荷失败：%s\n", kpath);
            img_release(&v);
            return 1;
        }
        if (kernel_bytes > (size_t)STFS_LAYOUT_KERNEL_MAX_BYTES) {
            fprintf(stderr, "内核载荷过大（%llu B）\n", (unsigned long long)kernel_bytes);
            free(kernel);
            img_release(&v);
            return 1;
        }
        secs = (uint32_t)((kernel_bytes + IMG_SECTOR - 1u) / IMG_SECTOR);
        if ((uint64_t)IMG_KERNEL_LBA + secs > v.sectors) {
            fprintf(stderr, "内核载荷位置越界\n");
            free(kernel);
            img_release(&v);
            return 1;
        }
        rc = v.dev.write_sectors(&v.dev, IMG_KERNEL_LBA, secs, kernel,
                                 STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &timed_out);
        if (rc != STFS_OK || done != secs) {
            fprintf(stderr, "写内核载荷失败：rc=%d done=%u/%u\n", (int)rc,
                    (unsigned)done, (unsigned)secs);
            free(kernel);
            img_release(&v);
            return 1;
        }
        memset(&req.boot_entries[0], 0, sizeof(req.boot_entries[0]));
        req.boot_entries[0].lba = IMG_KERNEL_LBA;
        req.boot_entries[0].size_bytes = (uint64_t)kernel_bytes;
        req.boot_entries[0].crc32c = stfs_sp_crc32c(kernel, kernel_bytes);
        req.boot_entries[0].role = STFS_BOOT_ROLE_KERNEL;
        req.boot_entry_count = 1u;
        printf("kernel: lba=%llu bytes=%llu crc32c=0x%08X\n",
               (unsigned long long)req.boot_entries[0].lba,
               (unsigned long long)req.boot_entries[0].size_bytes,
               (unsigned)req.boot_entries[0].crc32c);
        free(kernel);
    }

    /* —— 格式化（两份总账 + v2 扩展 + 引导表主/副）—— */
    rc = stfs_meta_ledger_format(&v.mctx, &req, NULL);
    printf("format: %s  rc=%d  label=%s  root_log_cluster=%u\n",
           (rc == STFS_OK) ? "ok" : "FAILED", (int)rc, req.label,
           (unsigned)req.root_log_cluster);
    if (rc != STFS_OK) {
        img_release(&v);
        return 1;
    }

    /* —— 根日志区：用 50 的公开格式 API 写头记录（簇 %u）—— */
    if (with_journal) {
        stfs_journal_context_t jctx;
        stfs_journal_head_init_options_t init;
        uint8_t headbuf[65536];
        uint32_t hb = v.payload_bytes;

        rc = img_journal_open(&v, &jctx, (stfs_cluster_t)IMG_ROOT_LOG_CLUSTER, 0u, 0);
        if (rc != STFS_OK) {
            fprintf(stderr, "打开日志层失败（%d）\n", (int)rc);
            img_release(&v);
            return 1;
        }
        memset(&init, 0, sizeof(init));
        init.struct_size = (uint32_t)sizeof(init);
        init.layer = STFS_JOURNAL_LAYER_TOP;
        init.folder_id = 1u;
        init.parent_folder_id = 0u;
        init.parent_slot = 0u;
        init.log_clusters = IMG_ROOT_LOG_CLUSTERS;
        init.entry_area_clusters = IMG_ROOT_LOG_ENTRY_CLUSTERS;
        init.data_cluster = 0u;
        init.data_clusters = IMG_ROOT_LOG_CLUSTERS - IMG_ROOT_LOG_ENTRY_CLUSTERS;
        init.generation = 1u;
        rc = stfs_journal_head_init(headbuf, hb, &init);
        if (rc == STFS_OK) {
            rc = stfs_journal_head_write(&jctx, (stfs_cluster_t)IMG_ROOT_LOG_CLUSTER,
                                         headbuf, hb);
        }
        printf("journal: root_area_cluster=%u clusters=%u  %s  rc=%d\n",
               (unsigned)IMG_ROOT_LOG_CLUSTER, (unsigned)IMG_ROOT_LOG_CLUSTERS,
               (rc == STFS_OK) ? "ok" : "FAILED", (int)rc);
        stfs_journal_close(&jctx);
        if (rc != STFS_OK) {
            img_release(&v);
            return 1;
        }
    }
    img_release(&v);
    printf("result: FORMAT_OK\n");
    return 0;
}

/* ★SELFHEAL 2（task-212）阶段 4：修复引擎（用户触发；报告 + 修总账 + 脏位）。
 *   ① 修前读数：ledger_verify / fs_check(FULL) / boot_probe / 盘上 DIRTY 位；
 *   ② --fix：RW 挂载（带 ATTR_MARK 门 + 允许降级读副总账）→ 用 40 的 ledger_repair 修副本
 *      → 重跑完整判据 → **判绿后显式清 DIRTY_FROM_CRASH**；仍红则显式置位（标受损）；
 *   ③ 无 --fix（dry-run）：只读挂载、只报不写（负对照：sha 不变）。
 *   纪律：不自动清位（清位只在 fs_check(FULL)+boot_probe+ledger_verify 全绿时发生）。 */
static int cmd_repair(const char *img, int fix)
{
    img_t v;
    stfs_volume_info_t info;
    stfs_meta_ledger_verify_result_t ver;
    stfs_fscheck_options_t fo;
    stfs_progress_t prog;
    stfs_meta_boot_probe_result_t bp;
    stfs_status_t rc, vrc, frc, brc;
    uint32_t pr = 0u, sr = 0u, wrote = 0u;
    int bad = 0;
    uint32_t pre_primary_ok = 0u, pre_secondary_ok = 0u, pre_differ = 0u;
    const uint64_t DIRTY = (uint64_t)STFS_VOLATTR_DIRTY_FROM_CRASH;

    rc = img_open(&v, img, IMG_DEFAULT_CLUSTER);
    if (rc != STFS_OK) { return 1; }
    printf("repair: image=%s mode=%s\n", img, (fix != 0) ? "fix" : "dry-run");

    /* 修前读数（只读挂载；允许降级是为了能看见「主坏副好」那类卷的账本现状）。 */
    rc = img_mount_readonly(&v, &info, 1u);
    memset(&ver, 0, sizeof(ver)); ver.struct_size = (uint32_t)sizeof(ver);
    memset(&fo, 0, sizeof(fo)); fo.struct_size = (uint32_t)sizeof(fo);
    memset(&prog, 0, sizeof(prog)); prog.struct_size = (uint32_t)sizeof(prog);
    memset(&bp, 0, sizeof(bp)); bp.struct_size = (uint32_t)sizeof(bp);
    if (rc == STFS_OK) {
        vrc = stfs_meta_ledger_verify(&v.mctx, (uint32_t)STFS_CHECK_FULL, &ver);
        fo.level = (uint32_t)STFS_CHECK_FULL;
        frc = stfs_meta_fs_check(v.volume, &fo, &prog);
        brc = stfs_meta_boot_probe(&v.mctx, &bp);
        printf("repair: pre  mount=ok ledger_verify rc=%d primary_ok=%u secondary_ok=%u copies_differ=%u ext_p=%u ext_s=%u\n",
               (int)vrc, (unsigned)ver.primary_ok, (unsigned)ver.secondary_ok,
               (unsigned)ver.copies_differ, (unsigned)ver.ext_primary_ok,
               (unsigned)ver.ext_secondary_ok);
        printf("repair: pre  fs_check(FULL) rc=%d boot_probe rc=%d (entries=%u from_secondary=%u)\n",
               (int)frc, (int)brc, (unsigned)bp.entry_count, (unsigned)bp.from_secondary);
        printf("repair: pre  vol_attrs=0x%llX dirty_from_crash=%u\n",
               (unsigned long long)info.vol_attrs,
               (unsigned)((info.vol_attrs & DIRTY) != 0ull));
        bad = (frc != STFS_OK || brc != STFS_OK || vrc != STFS_OK ||
               ver.primary_ok == 0u || ver.secondary_ok == 0u || ver.copies_differ != 0u);
        pre_primary_ok = ver.primary_ok;
        pre_secondary_ok = ver.secondary_ok;
        pre_differ = ver.copies_differ;
        img_release(&v);
    } else {
        printf("repair: pre  mount(read-only)=FAILED rc=%d\n", (int)rc);
        img_release(&v);
        /* 只读挂载失败：能做的只有报告（含无账只读？这里不猜 —— 修复需要可写挂载）。 */
        printf("repair: result CANNOT\n");
        return 1;
    }

    if (fix == 0) {
        printf("repair: dry-run ⇒ 零写（result %s）\n", (bad != 0) ? "PROBLEM" : "OK");
        return (bad != 0) ? 1 : 0;
    }

    /* --fix：RW 挂载（ATTR_MARK 门 + 允许降级读副副本；主坏时 40 挂载期就会用副副本重建主）。 */
    rc = img_open(&v, img, IMG_DEFAULT_CLUSTER);
    if (rc != STFS_OK) { return 1; }
    rc = img_mount_rw(&v, &info, (uint64_t)STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY, 1u);
    printf("repair: fix  mount(rw+ATTR_MARK)=%s rc=%d\n", (rc == STFS_OK) ? "ok" : "FAILED", (int)rc);
    if (rc != STFS_OK) {
        img_release(&v);
        printf("repair: result CANNOT\n");
        return 1;
    }

    /* 修副本：按**修前读数**决定（主坏副好 ⇒ repair(PRIMARY)；副坏/分叉而主好 ⇒ repair(SECONDARY)）。
     * 不看挂载后的现场：40 在可写挂载期已可能自动重建过副本（5c 段），用修前读数才看出该修谁。 */
    if (pre_primary_ok == 0u && pre_secondary_ok != 0u) {
        rc = stfs_meta_ledger_repair(&v.mctx, (uint32_t)STFS_META_LEDGER_PRIMARY, &pr);
        printf("repair: ledger_repair(PRIMARY) rc=%d repaired=%u\n", (int)rc, (unsigned)pr);
    } else if (pre_primary_ok != 0u && (pre_secondary_ok == 0u || pre_differ != 0u)) {
        rc = stfs_meta_ledger_repair(&v.mctx, (uint32_t)STFS_META_LEDGER_SECONDARY, &sr);
        printf("repair: ledger_repair(SECONDARY) rc=%d repaired=%u\n", (int)rc, (unsigned)sr);
    }

    /* 修后判绿：ledger_verify + fs_check(FULL) + boot_probe 全过才算绿。 */
    memset(&ver, 0, sizeof(ver)); ver.struct_size = (uint32_t)sizeof(ver);
    vrc = stfs_meta_ledger_verify(&v.mctx, (uint32_t)STFS_CHECK_FULL, &ver);
    memset(&fo, 0, sizeof(fo)); fo.struct_size = (uint32_t)sizeof(fo);
    fo.level = (uint32_t)STFS_CHECK_FULL;
    memset(&prog, 0, sizeof(prog)); prog.struct_size = (uint32_t)sizeof(prog);
    frc = stfs_meta_fs_check(v.volume, &fo, &prog);
    memset(&bp, 0, sizeof(bp)); bp.struct_size = (uint32_t)sizeof(bp);
    brc = stfs_meta_boot_probe(&v.mctx, &bp);
    bad = (frc != STFS_OK || brc != STFS_OK || vrc != STFS_OK ||
           ver.primary_ok == 0u || ver.secondary_ok == 0u || ver.copies_differ != 0u);
    printf("repair: post ledger_verify rc=%d primary_ok=%u secondary_ok=%u copies_differ=%u\n",
           (int)vrc, (unsigned)ver.primary_ok, (unsigned)ver.secondary_ok,
           (unsigned)ver.copies_differ);
    printf("repair: post fs_check(FULL) rc=%d boot_probe rc=%d\n", (int)frc, (int)brc);

    /* 脏位：判绿 ⇒ 显式清 DIRTY_FROM_CRASH；仍红 ⇒ 显式置位（标受损，绝不把坏的说成好的）。 */
    if (bad == 0) {
        rc = stfs_meta_ledger_attr_mark(&v.mctx, 0ull, DIRTY, &wrote);
        printf("repair: attr_mark(clear DIRTY) rc=%d wrote=%u\n", (int)rc, (unsigned)wrote);
        if (rc != STFS_OK) { bad = 1; }
    } else {
        rc = stfs_meta_ledger_attr_mark(&v.mctx, DIRTY, 0ull, &wrote);
        printf("repair: attr_mark(set DIRTY) rc=%d wrote=%u\n", (int)rc, (unsigned)wrote);
        if (rc != STFS_OK) { bad = 1; }
    }
    img_release(&v);
    printf("repair: result %s\n", (bad == 0) ? "OK" : "PROBLEM");
    return (bad != 0) ? 1 : 0;
}

/* task-237：旧卷（总账扩展 v3/v4）→ v5 的离线迁移入口（工具面）。成功后只读重挂一次自证。 */
static int cmd_migrate(const char *img)
{
    img_t v;
    stfs_meta_ledger_migrate_result_t res;
    stfs_status_t rc, rrc;
    stfs_volume_info_t info;

    rc = img_open(&v, img, IMG_DEFAULT_CLUSTER);
    if (rc != STFS_OK) { return 1; }
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    rc = stfs_meta_ledger_migrate_v5(&v.mctx, &res);
    printf("migrate: rc=%d from_version=%u copies_migrated=%u slots_written=%u already_v5=%u\n",
           (int)rc, (unsigned)res.from_version, (unsigned)res.copies_migrated,
           (unsigned)res.slots_written, (unsigned)res.already_v5);
    if (rc == STFS_OK) {
        memset(&info, 0, sizeof(info));
        info.struct_size = (uint32_t)sizeof(info);
        rrc = img_mount_readonly(&v, &info, 0u);
        printf("migrate: reopen(read-only) rc=%d\n", (int)rrc);
        if (rrc != STFS_OK) { rc = rrc; }
    }
    img_release(&v);
    printf("migrate: result %s\n", (rc == STFS_OK) ? "OK" : "PROBLEM");
    return (rc == STFS_OK) ? 0 : 1;
}

static int cmd_inspect(const char *img, uint32_t allow_degrade, int strict)
{
    img_t v;
    stfs_volume_info_t info;
    stfs_meta_ledger_verify_result_t ver;
    stfs_journal_context_t jctx;
    stfs_journal_recovery_report_t rep;
    stfs_journal_probe_options_t po;
    stfs_journal_location_t loc;
    stfs_status_t rc;
    int bad = 0;

    rc = img_open(&v, img, IMG_DEFAULT_CLUSTER);
    if (rc != STFS_OK) {
        return 1;
    }
    printf("image: %s  sectors=%llu  cluster=%u\n", img,
           (unsigned long long)v.sectors, (unsigned)v.cluster_size);

    /* —— 40：只读挂载 —— */
    rc = img_mount_readonly(&v, &info, allow_degrade);
    printf("mount(read-only): %s  rc=%d\n", (rc == STFS_OK) ? "ok" : "FAILED", (int)rc);
    if (rc != STFS_OK) {
        img_release(&v);
        return 1;
    }
    printf("volume: abi=%u.%u cluster=%u label=\"%s\" boot_stage=%u\n",
           (unsigned)info.abi_major, (unsigned)info.abi_minor,
           (unsigned)info.cluster_size, info.label, (unsigned)info.boot_stage);
    printf("volume: total_bytes=%llu free_bytes=%llu reserve_bytes=%llu snapshots=%u subvols=%u\n",
           (unsigned long long)info.total_bytes, (unsigned long long)info.free_bytes,
           (unsigned long long)info.emergency_reserve_bytes,
           (unsigned)info.snapshot_count, (unsigned)info.subvol_count);
    printf("volume: vol_attrs=0x%llX features_ignored=0x%llX\n",
           (unsigned long long)info.vol_attrs, (unsigned long long)info.features_ignored);

    memset(&ver, 0, sizeof(ver));
    ver.struct_size = (uint32_t)sizeof(ver);
    rc = stfs_meta_ledger_verify(&v.mctx, (uint32_t)STFS_CHECK_LEDGER, &ver);
    printf("ledger_verify: %s  rc=%d\n", (rc == STFS_OK) ? "ok" : "FAILED", (int)rc);
    if (rc != STFS_OK) {
        bad = 1;
    }

    /*
     * —— 40：引导文件表探测（**加性**：只读路径原先没有这一项）——
     *
     * 为什么必须探：引导文件表是**盘上冻结结构**，主/副各一份、各自带 CRC32C（见包 20
     * `stfs_disk_layout.h` 的 `stfs_disk_boot_table_t`，crc32c 覆盖 [0,116)）。40 的
     * `stfs_meta_boot_probe()` 本来就是"主 → 副降级 + 两份都不可信即报错"的实现点，
     * 但 L1 的只读路径此前**从不调用它** ⇒ 引导表被改坏时全链路无一处出声
     * （对抗性挑刺 `verify/adversarial_e2e.py` 第 ②/③ 项的实测）。
     * 与 `ledger_verify` 同一纪律：**降级必须可见**，两份皆坏即 `bad`（verify 退出码非 0）。
     */
    {
        stfs_meta_boot_probe_result_t bp;
        stfs_status_t brc;
        memset(&bp, 0, sizeof(bp));
        bp.struct_size = (uint32_t)sizeof(bp);
        brc = stfs_meta_boot_probe(&v.mctx, &bp);
        printf("boot_table: %s  rc=%d  entries=%u kernel_entries=%u bootable=%u from_secondary=%u\n",
               (brc == STFS_OK) ? "ok" : "FAILED", (int)brc, (unsigned)bp.entry_count,
               (unsigned)bp.kernel_entries, (unsigned)bp.bootable, (unsigned)bp.from_secondary);
        if (brc != STFS_OK) {
            bad = 1;      /* 主/副引导表都不可信（或读失败）：**终局**，如实报错 */
        }
    }

    /* —— 50：从总账取根 + 直寻根日志区 + 总账来源报告 —— */
    memset(&po, 0, sizeof(po));
    po.struct_size = (uint32_t)sizeof(po);
    po.consent_degrade = allow_degrade ? 1u : 0u;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_ledger_probe(&v.mctx, &po, &rep);
    printf("journal_probe: %s  rc=%d  source=%u reason=%u degraded=%u valid=%u copies_differ=%u root_cluster=%u\n",
           (rc == STFS_OK) ? "ok" : "FAILED", (int)rc, (unsigned)rep.source,
           (unsigned)rep.reason, (unsigned)rep.degraded, (unsigned)rep.valid,
           (unsigned)rep.copies_differ, (unsigned)rep.root_log_cluster);
    if (rc != STFS_OK) {
        bad = 1;
    }

    rc = img_journal_open(&v, &jctx, 0u, allow_degrade, 1);
    printf("journal_open: %s  rc=%d  root_cluster=%u\n",
           (rc == STFS_OK) ? "ok" : "FAILED", (int)rc, (unsigned)jctx.root_cluster);
    if (rc != STFS_OK) {
        bad = 1;
    } else {
        memset(&loc, 0, sizeof(loc));
        loc.struct_size = (uint32_t)sizeof(loc);
        rc = stfs_journal_locate(&jctx, NULL, 0u, &loc);
        printf("locate_root: %s  rc=%d  depth=%u folder_id=%u log_cluster=%u head_reads=%u\n",
               (rc == STFS_OK) ? "ok" : "FAILED", (int)rc, (unsigned)loc.depth,
               (unsigned)loc.folder_id, (unsigned)loc.log_cluster,
               (unsigned)loc.head_reads);
        if (rc != STFS_OK) {
            bad = 1;
        }
        stfs_journal_close(&jctx);
    }

    img_release(&v);
    printf("result: %s\n", (bad || (strict && 0)) ? "PROBLEM" : "OK");
    return (bad != 0) ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage();
        return 2;
    }
    if (strcmp(argv[1], "layout") == 0) {
        return cmd_layout();
    }
    if (strcmp(argv[1], "format") == 0) {
        if (argc < 3) {
            usage();
            return 2;
        }
        return cmd_format(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "repair") == 0) {
        int fix = 0;
        int i;
        if (argc < 3) {
            usage();
            return 2;
        }
        for (i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--fix") == 0) {
                fix = 1;
            } else {
                fprintf(stderr, "未知参数：%s\n", argv[i]);
                return 2;
            }
        }
        return cmd_repair(argv[2], fix);
    }
    if (strcmp(argv[1], "migrate") == 0) {
        if (argc < 3) {
            usage();
            return 2;
        }
        return cmd_migrate(argv[2]);
    }
    if (strcmp(argv[1], "info") == 0 || strcmp(argv[1], "verify") == 0) {
        uint32_t allow = 0u;
        int i;
        if (argc < 3) {
            usage();
            return 2;
        }
        for (i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--allow-degrade") == 0) {
                allow = 1u;
            } else {
                fprintf(stderr, "未知参数：%s\n", argv[i]);
                return 2;
            }
        }
        return cmd_inspect(argv[2], allow, strcmp(argv[1], "verify") == 0);
    }
    usage();
    return 2;
}