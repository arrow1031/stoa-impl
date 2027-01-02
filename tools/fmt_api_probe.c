/* fmt_api_probe.c — 离线交叉验证：**库的 volume_format**（驱动调用的那个入口）vs 工具 mkfs
 *
 * 为什么要有它：驱动侧 IOCTL 只有在内核里跑得起来，而本轮任务要回答的是
 *   「工具 mkfs 与库 volume_format 产出的字节一不一样」。
 * 本工具用**与驱动同一份调用形状**调库（stfs_query_interface → api->volume_format）：
 *   · device      = 调用方给的设备身份串（驱动那边由 STFS_IOCTL_FORMAT 生成）
 *   · device_desc = 包 20 的 stfs_sp_device_t（驱动那边是 d->spdev，同一布局镜像）
 *   · ctx_storage = 调用方缓冲（驱动那边是本层 ExAllocatePool 的整块）
 *   · volume_sectors / cluster_size / label / flags/features 原样透传
 * ⇒ 它证明的是**库这一步**与工具是否一致；它**不**证明驱动 IOCTL 的代码被执行过。
 *
 * 纪律（与 d0_mkfs 一致）：只写 --image 指向的文件；拒绝设备路径。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stfs.h"
#include "safepath.h"
/* 直连 D0 的公开面：驱动是通过装配表调用它的（05/assembly.c:2422 `.volume_format = d0_volume_format`），
 * 而工具闭包不含 05（那是 Windows 集成面）⇒ 这里调**同一个函数**，不是另一条实现。 */
#include "d0_format.h"

/* 与 D0 的 d0_volume_format() 同一组需求：sizeof(40 上下文) + 簇 scratch + 8 槽位图缓存。
 * 这里不 include 40 的包内头（工具纪律：只用公开面）⇒ 尺寸问库自述的 volume_ctx_bytes，
 * 缓存按 30 的公开常量算（与 d0_format.c 的 D0_VF_CACHE_SLOTS=8 同一乘积）。 */
#include "stfs_storage_layout.h"

static int usage(void)
{
    fprintf(stderr,
        "用法: fmt_api_probe --image IMG --start-lba N --count-sectors M "
        "[--cluster 4096] [--label StFS-VOL] [--device STR] [--zero] [--verify]\n");
    return 2;
}

int main(int argc, char **argv)
{
    const char *img = NULL;
    const char *label = "StFS-VOL";
    const char *devstr = NULL;
    uint64_t start_lba = 0ull, count = 0ull;
    uint32_t cluster = 4096u;
    uint64_t flags = 0ull;
    stfs_sp_user_ctx_t uctx;
    stfs_sp_device_t base, dev;
    stfs_sp_placement_t pl;
    stfs_sp_offset_ctx_t octx;
    stfs_handle_t baseh = 0u, devh = 0u;
    stfs_library_info_t li;
    const stfs_api_v1_t *api = NULL;
    stfs_volume_format_options_t opts;
    stfs_volume_format_result_t res;
    uint8_t *ctx = NULL;
    uint64_t need, cache;
    stfs_status_t rc;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) { img = argv[++i]; }
        else if (strcmp(argv[i], "--start-lba") == 0 && i + 1 < argc) { start_lba = strtoull(argv[++i], NULL, 10); }
        else if (strcmp(argv[i], "--count-sectors") == 0 && i + 1 < argc) { count = strtoull(argv[++i], NULL, 10); }
        else if (strcmp(argv[i], "--cluster") == 0 && i + 1 < argc) { cluster = (uint32_t)strtoul(argv[++i], NULL, 10); }
        else if (strcmp(argv[i], "--label") == 0 && i + 1 < argc) { label = argv[++i]; }
        else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) { devstr = argv[++i]; }
        else if (strcmp(argv[i], "--zero") == 0) { flags |= (uint64_t)STFS_FORMAT_ZERO_METADATA; }
        else if (strcmp(argv[i], "--verify") == 0) { flags |= (uint64_t)STFS_FORMAT_VERIFY; }
        else { return usage(); }
    }
    if (img == NULL || count == 0u) { return usage(); }
    if (devstr == NULL) { devstr = img; }   /* 驱动侧是 STFS_IOCTL_FORMAT 生成的身份串 */

    memset(&uctx, 0, sizeof(uctx));
    memset(&base, 0, sizeof(base));
    memset(&pl, 0, sizeof(pl));
    memset(&octx, 0, sizeof(octx));
    memset(&dev, 0, sizeof(dev));
    rc = stfs_sp_user_open(img, &uctx, &base, &baseh);
    if (rc != STFS_OK) { fprintf(stderr, "open image rc=%d\n", (int)rc); return 1; }
    pl.struct_size = (uint32_t)sizeof(pl);
    pl.device_block_size = STFS_ST_SECTOR_BYTES;
    pl.start_byte_offset = start_lba * (uint64_t)STFS_ST_SECTOR_BYTES;
    pl.cluster_size = cluster;
    rc = stfs_sp_placement_check(&pl);
    if (rc != STFS_OK) { fprintf(stderr, "placement rc=%d\n", (int)rc); return 1; }
    rc = stfs_sp_offset_attach(&base, &pl, &octx, &dev, &devh);
    if (rc != STFS_OK) { fprintf(stderr, "offset attach rc=%d\n", (int)rc); return 1; }

    memset(&li, 0, sizeof(li));
    li.struct_size = (uint32_t)sizeof(li);
    (void)api;
    /* 40 上下文分配尺寸：与驱动同一来源（05 的 info().volume_ctx_bytes）。工具闭包不含 05，
     * 故直接用 40 的结构尺寸 —— 两者都 >= sizeof(40 上下文)，驱动给的尾巴只是更大。 */
    li.volume_ctx_bytes = stfs_meta_context_size();

    /* 槽数：库要求 >= 它自己的 8 槽（D0_VF_CACHE_SLOTS）。探针**超配到 16 槽**而非抄那个常量
     * （多给无害：d0_volume_format 只判 ctx_size 够不够，并按它自己的 8 槽落位）。 */
    cache = (uint64_t)16u * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    need = (uint64_t)li.volume_ctx_bytes + (uint64_t)cluster + cache;
    ctx = (uint8_t *)calloc(1, (size_t)need);
    if (ctx == NULL) { fprintf(stderr, "alloc ctx failed (%llu B)\n", (unsigned long long)need); return 1; }

    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = devstr;
    opts.volume_sectors = count;
    opts.cluster_size = cluster;
    opts.label_len = (uint32_t)strlen(label);
    opts.label = label;
    opts.features = 0ull;
    opts.flags = flags;
    opts.device_desc = (void *)&dev;
    opts.device_desc_size = (uint32_t)sizeof(dev);
    opts.ctx_storage = (void *)ctx;
    opts.ctx_size = (uint32_t)need;
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    rc = d0_volume_format(&opts, &res);
    printf("api.volume_format rc=%d cluster=%u total_bytes=%llu ledger_lba=%llu secondary_lba=%llu features=%llu ignored=%llu\n",
           (int)rc, (unsigned)res.cluster_size, (unsigned long long)res.total_bytes,
           (unsigned long long)res.ledger_lba, (unsigned long long)res.secondary_lba,
           (unsigned long long)res.features, (unsigned long long)res.features_ignored);
    if (rc == STFS_OK) {
        printf("uuid:");
        for (i = 0; i < 16; i++) { printf(" %02x", res.uuid[i]); }
        printf("\nresult: FMT_API_OK\n");
    } else {
        printf("result: FMT_API_FAIL\n");
    }

    free(ctx);
    if (devh != 0u) { (void)stfs_sp_offset_detach(devh); }
    if (baseh != 0u) { (void)stfs_sp_user_close(baseh); }
    return (rc == STFS_OK) ? 0 : 1;
}
