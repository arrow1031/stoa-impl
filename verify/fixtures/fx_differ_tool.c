/* fx_differ_tool.c — 宿主侧造"主/副总账 txn 不一致"的负对照样本（task-33）
 *
 * 为什么用它而不是手改字节：stfs_fx_set_txn() 是夹具的**正规入口**，会同时重写两份总账
 * 与 EXT 记录（手改只改副本 txn 会被工具判成 secondary invalid，而不是 differ）。
 *
 * 用法： fx_differ_tool <out.img> [primary_txn] [secondary_txn] [cluster]
 * 产物： 128 MiB 的最小可挂载卷镜像（分区从 LBA0 起），两份总账 txn 故意不同。
 */
#include <stdio.h>
#include <stdlib.h>
#include "stfs_fixture.h"

int main(int argc, char **argv)
{
    uint64_t bytes = (uint64_t)STFS_FX_VOLUME_SECTORS * 512ull;
    uint64_t p = (argc > 2) ? strtoull(argv[2], NULL, 0) : 1ull;
    uint64_t s = (argc > 3) ? strtoull(argv[3], NULL, 0) : 2ull;
    uint32_t cl = (argc > 4) ? (uint32_t)strtoul(argv[4], NULL, 0) : 4096u;
    stfs_fx_volume_t v;
    uint8_t *img;
    FILE *f;

    if (argc < 2) { fprintf(stderr, "usage: %s <out.img> [p] [s] [cluster]\n", argv[0]); return 2; }
    img = (uint8_t *)calloc(1, (size_t)bytes);
    if (img == NULL) { fprintf(stderr, "oom\n"); return 3; }
    if (stfs_fx_init(&v, img, bytes, cl) != STFS_OK) { fprintf(stderr, "fx_init failed\n"); return 4; }
    if (stfs_fx_build_minimal(&v) != STFS_OK) { fprintf(stderr, "fx_build_minimal failed\n"); return 5; }
    if (stfs_fx_set_txn(&v, p, s) != STFS_OK) { fprintf(stderr, "fx_set_txn failed\n"); return 6; }
    f = fopen(argv[1], "wb");
    if (f == NULL) { fprintf(stderr, "open out failed\n"); return 7; }
    if (fwrite(img, 1, (size_t)bytes, f) != (size_t)bytes) { fclose(f); return 8; }
    fclose(f);
    printf("DIFFER_OK primary=%llu secondary=%llu bytes=%llu cluster=%u\n",
           (unsigned long long)p, (unsigned long long)s, (unsigned long long)bytes, (unsigned)cl);
    free(img);
    return 0;
}
