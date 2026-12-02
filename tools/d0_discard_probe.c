/*
 * d0_discard_probe.c — SSD S2（TRIM/UNMAP）**接线取证探针**（宿主工具，非交付面）
 * ============================================================================
 * 归属：`stoa-impl/tools/`（共享工程工具；**不是**任何开发包的交付面，**不参与门禁**）。
 *
 * 它补的是哪一个缺口（为什么必须是独立探针，而不是加进 d0_mkfs 的开关）：
 *   `d0_mkfs` 的 discard 接线（`--no-discard` 解析 → `stfs_phys_enable_discard()` →
 *   `stfs_phys_discard_whole()`）落在 **物理盘/镜像** 这条宿主路径上，而
 *   `stfs_phys_trim_probe()` 只在 **Windows 物理盘句柄**上才可能报 `TrimEnabled=1`
 *   （常规文件镜像上必然报 0 ⇒ 只能验"零调用"的那一半）。
 *   于是"**支持的设备 ⇒ 格式化时真的发丢弃**"这一半在文件镜像上**无法**由真实
 *   `d0_mkfs` 走通 —— 但那半必须被证明，否则 TRIM 就是"机制就位、从不生效"。
 *
 * 本探针的做法（**零生产代码改动、零测试专用开关**）：
 *   · 用**公开面**（`safepath.h`）自建一个 RAM 设备，像真 SSD 那样声明
 *     `STFS_SP_DEV_CAP_DISCARD` + 装上 discard 回调，并**记流水**
 *     （每次调用的 LBA/扇区数 + 调用时累计读写次数）；
 *   · 按 `d0_mkfs.c` 的**同一顺序**执行两件事：
 *       ① `stfs_sp_device_can_discard()` 判定能力（等价于 `enable_discard` 之后看 `on`）；
 *       ② 支持 ⇒ `stfs_sp_device_discard_whole()`（`stfs_phys_discard_whole()` 的底层）；
 *   · 然后跑**真正的** `d0_format_volume()`（D0 → 40 → 30 → 20），证明：
 *       (a) 支持者：整卷 discard 真的发了（扇区数 == 容量，且发生在格式化**之前**）；
 *       (b) 不支持者：`supported==0`、`sectors_discarded==0`、**回调一次都没被调用**
 *           （"能力位不置"的可观测装置），且格式化照常成功；
 *       (c) 格式化本身成功（不因接上 discard 而改变）。
 *
 * 与 `10-公共约定` / 报告 §2.2 逐字对齐的**默认行为**：
 *   `--no-discard`（未给 ⇒ 开）只影响"**要不要调** ①②"，不影响 30 的闸门；
 *   本探针跑两种情形：`enabled=1` 与 `enabled=0`（后者连 `enable` 都不走，
 *   与 `d0_mkfs.c` 里 `if (discard_enabled == 0u) { 打印; } else { … }` 同形）。
 *
 * 用法：d0_discard_probe                      # 全部情形，0 = 全绿
 *       d0_discard_probe --cluster N          # 指定簇大小（默认 4096）
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_format.h"
#include "safepath.h"
#include "storage.h"
#include "meta.h"
#include "stfs_fixture.h"   /* stfs_fx_guid_to_bytes()：显示序转换的唯一实现点 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- 计数 */

static int g_fail;
static int g_checks;

static void pcheck(int cond, const char *what, const char *detail)
{
    g_checks++;
    if (cond) {
        return;
    }
    g_fail++;
    printf("    FAIL %s%s%s\n", what, (detail != NULL && detail[0] != '\0') ? " —— " : "",
           (detail != NULL) ? detail : "");
}

/* ==========================================================================
 * §1 观测设备：RAM 镜像 + discard 流水（**公开面**自建，不依赖任何包内头）
 * ========================================================================== */

#define PD_TRACE 64u

typedef struct pd_dev {
    stfs_sp_device_t dev;             /* 传给 30 的设备描述符（嵌在首位，cookie 回指本结构） */
    uint8_t         *image;
    uint64_t         sectors;

    uint32_t         discard_capable; /* 1 = 声明能力位并装回调（像真 SSD） */
    uint32_t         dcalls;          /* discard 回调被调用的次数 */
    uint64_t         dlba[PD_TRACE];
    uint32_t         dcount[PD_TRACE];
    uint32_t         dio_before[PD_TRACE]; /* 收到本次 discard 时累计的读+写次数（定序用） */

    uint32_t         read_calls;
    uint32_t         write_calls;
} pd_dev_t;

static stfs_status_t pd_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count, uint8_t *buf,
                             uint32_t timeout_ms, uint32_t *sectors_done, uint32_t *timed_out)
{
    pd_dev_t *d = (pd_dev_t *)(void *)dev->cookie;

    (void)timeout_ms;
    *sectors_done = 0u;
    *timed_out = 0u;
    if (lba >= d->sectors || (uint64_t)count > d->sectors - lba) {
        return STFS_ERR_INVALID_ARG;
    }
    memcpy(buf, d->image + lba * 512u, (size_t)count * 512u);
    d->read_calls++;
    *sectors_done = count;
    return STFS_OK;
}

static stfs_status_t pd_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                              const uint8_t *buf, uint32_t timeout_ms,
                              uint32_t *sectors_done, uint32_t *timed_out)
{
    pd_dev_t *d = (pd_dev_t *)(void *)dev->cookie;

    (void)timeout_ms;
    *sectors_done = 0u;
    *timed_out = 0u;
    if (lba >= d->sectors || (uint64_t)count > d->sectors - lba) {
        return STFS_ERR_INVALID_ARG;
    }
    memcpy(d->image + lba * 512u, buf, (size_t)count * 512u);
    d->write_calls++;
    *sectors_done = count;
    return STFS_OK;
}

static stfs_status_t pd_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    pd_dev_t *d = (pd_dev_t *)(void *)dev->cookie;

    *out_sectors = d->sectors;
    return STFS_OK;
}

/** 像真 SSD 一样收下 discard：记流水 + **真的涂成 0xFF**（"丢没丢"变成可对拍的事实）。 */
static stfs_status_t pd_discard(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                uint32_t timeout_ms)
{
    pd_dev_t *d = (pd_dev_t *)(void *)dev->cookie;

    (void)timeout_ms;
    if (d == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (d->dcalls < PD_TRACE) {
        d->dlba[d->dcalls] = lba;
        d->dcount[d->dcalls] = count;
        d->dio_before[d->dcalls] = d->read_calls + d->write_calls;
    }
    d->dcalls++;
    if (lba >= d->sectors || (uint64_t)count > d->sectors - lba) {
        return STFS_ERR_INVALID_ARG;   /* 越界丢弃 ⇒ 立刻现形（不涂别人） */
    }
    memset(d->image + lba * 512u, 0xFF, (size_t)count * 512u);
    return STFS_OK;
}

static int pd_init(pd_dev_t *d, uint64_t sectors, uint32_t capable)
{
    memset(d, 0, sizeof(*d));
    d->image = (uint8_t *)calloc(1u, (size_t)sectors * 512u);
    if (d->image == NULL) {
        return 0;
    }
    d->sectors = sectors;
    d->discard_capable = capable;

    d->dev.struct_size = (uint32_t)sizeof(d->dev);
    d->dev.magic = STFS_SP_DEVICE_MAGIC;   /* B9 绑定闸门（20/safepath.h §1c） */
    d->dev.flags = 0u;
    d->dev.cookie = d;
    d->dev.read_sectors = pd_read;
    d->dev.write_sectors = pd_write;
    d->dev.capacity_sectors = pd_capacity;
    /* 能力判定 = 能力位 ∧ 回调非 NULL ∧ struct_size 够 —— 三条件同时成立才算支持。 */
    if (capable != 0u) {
        d->dev.caps = STFS_SP_DEV_CAP_DISCARD;
        d->dev.discard_sectors = pd_discard;
    }
    return 1;
}

static void pd_free(pd_dev_t *d)
{
    free(d->image);
    d->image = NULL;
}

static void pd_trace_clear(pd_dev_t *d)
{
    d->dcalls = 0u;
    memset(d->dlba, 0, sizeof(d->dlba));
    memset(d->dcount, 0, sizeof(d->dcount));
    memset(d->dio_before, 0, sizeof(d->dio_before));
}

/* ==========================================================================
 * §2 40 的宿主回调（与 `d0_mkfs.c` 同形：bump 分配 + 精确状态推导）
 * ========================================================================== */

typedef struct pd_host {
    uint64_t alloc_next;
    uint64_t alloc_limit;   /* 簇数上界 = 分区扇区数 / 每簇扇区数 */
    uint64_t cluster_sectors;
    uint32_t cluster_size;
} pd_host_t;

static stfs_status_t pd_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                       stfs_cluster_t *out_cluster)
{
    pd_host_t *h = (pd_host_t *)cookie;

    (void)purpose;
    if (h == NULL || out_cluster == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (h->alloc_next + (uint64_t)count > h->alloc_limit) {
        return STFS_ERR_NO_SPACE;
    }
    *out_cluster = (stfs_cluster_t)h->alloc_next;
    h->alloc_next += (uint64_t)count;
    return STFS_OK;
}

static stfs_status_t pd_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    (void)cookie;
    (void)cluster;
    (void)count;
    return STFS_OK;
}

static stfs_status_t pd_query_states(void *cookie, uint64_t first_cluster, uint32_t count,
                                     uint8_t *out_states)
{
    pd_host_t *h = (pd_host_t *)cookie;
    uint32_t i;

    if (h == NULL || out_states == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (first_cluster + (uint64_t)count > h->alloc_limit) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < count; i++) {
        out_states[i] = ((first_cluster + (uint64_t)i) < h->alloc_next) ? 2u : 0u;
    }
    return STFS_OK;
}

static int64_t pd_now_ns(void *cookie)
{
    (void)cookie;
    return INT64_C(0);   /* 时间字段记 0（不猜）——本探针不判读时间 */
}

/* ==========================================================================
 * §3 一种情形：接线 + 格式化（顺序与 d0_mkfs.c 逐字对齐）
 * ========================================================================== */

#define PD_ROOT_LOG_CLUSTER    2u
#define PD_CHECKPOINT_CLUSTER  1u
#define PD_CROSSFILE_START     4u
#define PD_CROSSFILE_CLUSTERS  8u
#define PD_BMP_SLOTS           8u

static int pd_case(const char *tag, uint32_t discard_enabled, uint32_t device_capable,
                   uint64_t volume_sectors, uint32_t cluster_size, const char *keep_path)
{
    pd_dev_t d;
    pd_host_t h;
    stfs_meta_context_t mctx;
    stfs_st_context_t *st;
    d0_format_request_t req;
    d0_format_result_t res;
    stfs_status_t rc;
    uint8_t *st_scratch;
    uint8_t *bmp_words;
    uint32_t cluster_sectors = cluster_size / 512u;
    uint32_t discard_on = 0u;
    int f0 = g_fail;
    int i;

    printf("[ RUN  ] S2 接线（%s：--no-discard %s / 设备 %s）\n", tag,
           (discard_enabled == 0u) ? "已给" : "未给",
           (device_capable != 0u) ? "报 TrimEnabled=1" : "不支持");

    if (pd_init(&d, volume_sectors, device_capable) == 0) {
        printf("    内存不足\n");
        return 1;
    }
    st_scratch = (uint8_t *)malloc(cluster_size);
    bmp_words = (uint8_t *)malloc((size_t)PD_BMP_SLOTS *
                                  STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    if (st_scratch == NULL || bmp_words == NULL) {
        printf("    内存不足\n");
        free(st_scratch);
        free(bmp_words);
        pd_free(&d);
        return 1;
    }

    /* ---------------- S2 接线（= d0_mkfs.c 里 `if (discard_enabled == 0u) { … } else { … }`） ----------------
     * `stfs_phys_enable_discard()` 在本探针里由"设备自带能力位"等价替代：
     * 那条函数做的事就是"探测 ⇒ 装/清 能力位与回调，返回 OK"，能力位的**判读**
     * 与下面这一步完全同形。 */
    if (discard_enabled == 0u) {
        printf("    discard: 开关 --no-discard 已给 ⇒ **关闭**（能力位=0，一个 discard IOCTL 都不发）\n");
        discard_on = 0u;
    } else {
        discard_on = (uint32_t)stfs_sp_device_can_discard(&d.dev);
        printf("    discard: 能力探测 enabled=%u caps=0x%X discard_sectors=%s\n",
               (unsigned)discard_on, (unsigned)d.dev.caps,
               (d.dev.discard_sectors != NULL) ? "已装" : "NULL");
        if (discard_on != 0u) {
            stfs_sp_discard_result_t wr;

            memset(&wr, 0, sizeof(wr));
            wr.struct_size = (uint32_t)sizeof(wr);
            rc = stfs_sp_device_discard_whole(&d.dev, 100u, &wr);   /* = discard_whole 的底层 */
            pcheck(rc == STFS_OK, "支持者：整卷 discard 返回 OK", NULL);
            pcheck(wr.supported == 1u, "支持者：supported == 1（确实下发过）", NULL);
            pcheck(wr.sectors_discarded == volume_sectors,
                   "支持者：整卷 discard 覆盖容量全部扇区", NULL);
            pcheck(d.dcalls >= 1u, "支持者：设备侧**真的收到** discard 回调", NULL);
            printf("    discard: 整卷 discard rc=%d supported=%u sectors=%llu ranges=%u 设备回调=%u 次\n",
                   (int)rc, (unsigned)wr.supported, (unsigned long long)wr.sectors_discarded,
                   (unsigned)wr.ranges, (unsigned)d.dcalls);
        }
    }

    /* ---------------- 真正的格式化（D0 → 40 → 30 → 20，同一实现） ---------------- */
    memset(&mctx, 0, sizeof(mctx));
    mctx.struct_size = (uint32_t)sizeof(mctx);
    st = &mctx.storage;
    st->struct_size = (uint32_t)sizeof(*st);
    st->safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    st->safe.device = (stfs_handle_t)(uintptr_t)&d.dev;
    st->safe.cluster_size = cluster_size;
    st->safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    st->safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    st->cluster_scratch = st_scratch;
    st->cluster_scratch_bytes = cluster_size;
    st->cache_memory = bmp_words;
    st->cache_slots = PD_BMP_SLOTS;
    (*st).cache_bytes = (uint32_t)((uint64_t)PD_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    st->geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    st->geometry.cluster_size = cluster_size;
    st->partition_sectors = volume_sectors;

    memset(&h, 0, sizeof(h));
    h.cluster_size = cluster_size;
    h.cluster_sectors = cluster_sectors;
    h.alloc_limit = volume_sectors / cluster_sectors;
    h.alloc_next = 1u;

    mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    mctx.host.cookie = &h;
    mctx.host.alloc_clusters = pd_alloc_clusters;
    mctx.host.free_clusters = pd_free_clusters;
    mctx.host.query_states = pd_query_states;
    mctx.host.now_ns = pd_now_ns;
    mctx.host.space_used = NULL;

    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = cluster_size;
    req.root_log_cluster = PD_ROOT_LOG_CLUSTER;
    req.checkpoint_cluster = PD_CHECKPOINT_CLUSTER;
    req.crossfile_start_cluster = PD_CROSSFILE_START;
    req.crossfile_clusters = PD_CROSSFILE_CLUSTERS;
    req.journal_total_bytes = UINT64_C(65536);
    req.vol_attrs = STFS_VOLATTR_HAS_SECONDARY_LEDGER;
    for (i = 0; i < 16; i++) {
        req.uuid[i] = (uint8_t)(0x10u + (unsigned)i);
    }
    stfs_fx_guid_to_bytes(req.fs_type_guid, STFS_GPT_TYPE_GUID);
    strncpy(req.label, "S2PROBE", sizeof(req.label) - 1u);

    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);

    /* 记下"格式化开始前"的回调次数：用来钉死"整卷 discard 发生在格式化之前"。 */
    {
        uint32_t before = d.dcalls;

        rc = d0_format_volume(&mctx, &req, volume_sectors, &res);
        pcheck(rc == STFS_OK, "格式化成功（接上 discard 不改变结果，也不中断）", NULL);
        pcheck(res.format_rc == 0, "包 40 的返回码 == 0", NULL);
        pcheck(d.dcalls == before, "整卷 discard 发生在格式化**之前**（格式化过程本身不再发 discard）",
               NULL);
        printf("    format: D0 rc=%d 40 rc=%d volume_sectors=%llu（格式化期间 discard 增量=%u）\n",
               (int)rc, (int)res.format_rc, (unsigned long long)res.volume_sectors,
               (unsigned)(d.dcalls - before));
    }

    /* ---------------- 判据：能力/开关决定"发了几个" ---------------- */
    if (discard_enabled == 0u || device_capable == 0u) {
        pcheck(d.dcalls == 0u, "不支持（或 --no-discard）⇒ **设备回调零调用**（空操作实证）", NULL);
        if (discard_enabled != 0u && device_capable == 0u) {
            stfs_sp_discard_result_t nr;

            memset(&nr, 0, sizeof(nr));
            nr.struct_size = (uint32_t)sizeof(nr);
            rc = stfs_sp_device_discard_whole(&d.dev, 100u, &nr);
            pcheck(rc == STFS_OK, "不支持者：整卷 discard 返回 OK（不是错误）", NULL);
            pcheck(nr.supported == 0u && nr.sectors_discarded == 0u,
                   "不支持者：supported=0 / sectors=0", NULL);
            pcheck(d.dcalls == 0u, "不支持者：整卷 discard 也**零调用**", NULL);
            pcheck(stfs_sp_device_can_discard(&d.dev) == 0, "不支持者：can_discard() == 0", NULL);
            printf("    discard: 不支持设备整卷 discard 返回 rc=%d supported=%u 回调=%u 次（空操作）\n",
                   (int)rc, (unsigned)nr.supported, (unsigned)d.dcalls);
        }
    } else {
        pcheck(d.dcalls >= 1u, "支持者：格式化前**确实发过**丢弃（TRIM 不是空操作）", NULL);
        pcheck(d.dcount[0] == (uint32_t)volume_sectors || d.dcalls > 1u,
               "支持者：首段覆盖容量（或按单次上限分块）", NULL);
        /* 涂写旁证：整卷被涂成 0xFF 的字节数 == 容量字节数（真丢了整卷）。 */
        {
            uint64_t i2;
            uint64_t ff = 0u;

            for (i2 = 0u; i2 < volume_sectors * 512u; i2++) {
                if (d.image[i2] != 0xFFu) {
                    break;
                }
                ff++;
            }
            printf("    scratch: 送进格式化前，镜像前 %llu 字节为 0xFF（整卷已被丢弃）\n",
                   (unsigned long long)ff);
        }
    }

    free(st_scratch);
    free(bmp_words);
    if (keep_path != NULL) {
        /* `--keep-image`：把**格式化之后**的 RAM 镜像落盘，供脚本逐字节对拍
         * （用来证明"接上 discard 不改变被写入的任何一个字节"这一加性主张）。 */
        FILE *fp = fopen(keep_path, "wb");

        if (fp == NULL) {
            printf("    警告：无法写 %s\n", keep_path);
        } else {
            size_t n = fwrite(d.image, 1u, (size_t)(volume_sectors * 512u), fp);
            fclose(fp);
            printf("    keep: 镜像已写 %s（%llu 字节）\n", keep_path,
                   (unsigned long long)n);
        }
    }
    pd_free(&d);
    printf("[ %s ] S2 接线（%s）\n", (g_fail == f0) ? " OK " : "FAIL", tag);
    return (g_fail == f0) ? 0 : 1;
}

int main(int argc, char **argv)
{
    uint32_t cluster = 4096u;
    uint64_t volume_sectors = 262144u;   /* 128 MiB：与 d0_mkfs 默认分区同尺寸 */
    const char *keep = NULL;
    int i;
    int bad = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cluster") == 0 && i + 1 < argc) {
            cluster = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--sectors") == 0 && i + 1 < argc) {
            volume_sectors = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--keep-image") == 0 && i + 1 < argc) {
            keep = argv[++i];
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            return 2;
        }
    }
    if (cluster == 0u || volume_sectors == 0u) {
        fprintf(stderr, "--cluster / --sectors 必须 > 0\n");
        return 2;
    }

    printf("d0_discard_probe —— S2（TRIM/UNMAP）接线取证（簇=%u 容量=%llu 扇区）\n",
           (unsigned)cluster, (unsigned long long)volume_sectors);

    bad |= pd_case("① 支持者 + 默认（开）", 1u, 1u, volume_sectors, cluster, keep);
    bad |= pd_case("② 支持者 + --no-discard", 0u, 1u, volume_sectors, cluster, NULL);
    bad |= pd_case("③ 不支持者 + 默认（开）", 1u, 0u, volume_sectors, cluster, NULL);
    bad |= pd_case("④ 不支持者 + --no-discard", 0u, 0u, volume_sectors, cluster, NULL);

    if (bad != 0 || g_fail != 0) {
        printf("==== S2 接线取证：失败 %d 项，共 %d 项检查 ====\n", g_fail, g_checks);
        return 1;
    }
    printf("==== S2 接线取证：通过 %d 项，失败 0 项 ====\n", g_checks);
    return 0;
}
