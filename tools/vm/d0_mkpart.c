/*
 * d0_mkpart.c — 宿主器具：用 **D0 的接口**建一张带 StFS 分区的真镜像
 * ============================================================================
 * 归属：`tools/vm/`（共享工程工具，归底层/协调）。**不是开发包**。
 *
 * 为什么需要它：`AC-D0.25`（镜像级端到端）的判据是"**用 D0 的接口建分区**
 * → 包 20 按偏移读回 StFS 卷"。分区表的生成与解析在全仓只有一份实现
 * （`D0-卷与分区管理/d0_part_table.c`，纯逻辑层），故本器具**链接 D0 的源**、
 * 只经它的公开面调用（`d0_mbr_add_partition` / `d0_mbr_generate` / `d0_mbr_parse`
 * / `d0_disk_classify`），**不自己拼 MBR 字节**。
 *
 * 类型字节取自 `stfs.h` 的单一事实源 `STFS_MBR_TYPE_BYTE`（本文件不写字面量，
 * 也不碰 `0x8E` 禁区）——这正是 `AC-D0.16` 要求的用法。
 *
 * 产出布局：
 *     out.img = [LBA 0..] MBR（分区 1：起始 LBA = start_lba，扇区数 = count）
 *               [start_lba*512..] vol.img 的**逐字节副本**（真 StFS 卷）
 *     尾部补齐到 4096 的整数倍（同一份镜像要挂成 512 与 4096 两种真设备）。
 *
 * 两种卷体来源（`AC-D0.25` 的"卷体由 D0 格式化入口产出"那一半）：
 *     默认                卷体 = `argv[1]` 指向的现成镜像（逐字节搬进分区）；
 *     `--vol-d0`          卷体**不由任何现成镜像提供**：分区区域留空，
 *                         随后由 `D0` 的格式化入口（`tools/d0_mkfs --partition`，
 *                         即 `d0_format_layout()` + `d0_format_volume()`）在该分区里
 *                         **就地产出** StFS 卷结构。此时 `argv[1]` 仅作占位参数、
 *                         必须存在（保留原有调用形态，避免第二条用法分支）。
 *
 * 用法：
 *     d0_mkpart <vol.img> <out.img> <start_lba> <count_sectors> [--vol-d0]
 */

#include "stfs.h"
#include "d0_part_table.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MK_CHUNK (64u * 1024u)

static int copy_into(FILE *fout, uint64_t offset, const char *src, uint64_t *out_bytes)
{
    FILE *fin = fopen(src, "rb");
    static unsigned char buf[MK_CHUNK];
    uint64_t total = 0;
    size_t n;

    if (fin == NULL) {
        fprintf(stderr, "打不开源卷：%s\n", src);
        return 0;
    }
    if (fseek(fout, (long)offset, SEEK_SET) != 0) {
        fprintf(stderr, "定位失败\n");
        fclose(fin);
        return 0;
    }
    while ((n = fread(buf, 1, sizeof(buf), fin)) > 0) {
        if (fwrite(buf, 1, n, fout) != n) {
            fprintf(stderr, "写出失败\n");
            fclose(fin);
            return 0;
        }
        total += (uint64_t)n;
    }
    fclose(fin);
    *out_bytes = total;
    return 1;
}

static int write_zeros(FILE *fout, uint64_t from, uint64_t to)
{
    static unsigned char zero[MK_CHUNK];
    uint64_t off;

    for (off = from; off < to; ) {
        uint64_t left = to - off;
        size_t n = (left > (uint64_t)sizeof(zero)) ? sizeof(zero) : (size_t)left;

        if (fseek(fout, (long)off, SEEK_SET) != 0 || fwrite(zero, 1, n, fout) != n) {
            return 0;
        }
        off += (uint64_t)n;
    }
    return 1;
}

/**
 * 分区体是否**整段为零**（`--vol-d0` 的"留空待 D0 格式化"复核）。
 *
 * 为什么值得复核：`--vol-d0` 的全部立论是"分区里**没有**任何现成卷体，
 * 卷结构只可能来自随后的 D0 格式化入口"。若这里读出非零字节，说明卷体
 * 另有来源 ⇒ 立论不成立，必须当场判失败（而不是让下游把脏字节读成"证据"）。
 * 返回 1 = 整段为零。
 */
static int read_all_zero(FILE *f, uint64_t from, uint64_t bytes)
{
    static unsigned char buf[MK_CHUNK];
    uint64_t left = bytes;
    size_t i;
    size_t n;

    if (fseek(f, (long)from, SEEK_SET) != 0) {
        return 0;
    }
    while (left > 0u) {
        n = (left > (uint64_t)sizeof(buf)) ? sizeof(buf) : (size_t)left;
        if (fread(buf, 1, n, f) != n) {
            return 0;
        }
        for (i = 0u; i < n; i++) {
            if (buf[i] != 0u) {
                return 0;
            }
        }
        left -= (uint64_t)n;
    }
    return 1;
}

int main(int argc, char **argv)
{
    d0_mbr_table_t t;
    d0_partition_t p;
    d0_mbr_table_t back;
    d0_table_kind_t kind = D0_TABLE_NONE;
    unsigned char mbr[512];
    unsigned char sec1[512];
    unsigned char rd[512];
    uint64_t start_lba, count, vol_bytes = 0, off_bytes, total;
    uint32_t slot = 0;
    FILE *fout;
    stfs_status_t rc;
    int vol_d0 = 0;
    int argi;

    for (argi = 5; argi < argc; argi++) {
        if (strcmp(argv[argi], "--vol-d0") == 0) {
            vol_d0 = 1;
        } else {
            fprintf(stderr, "未知参数：%s（只认 --vol-d0）\n", argv[argi]);
            return 2;
        }
    }
    if (argc < 5) {
        fprintf(stderr, "用法：d0_mkpart <vol.img> <out.img> <start_lba> <count_sectors>"
                        " [--vol-d0]\n");
        return 2;
    }
    start_lba = strtoull(argv[3], NULL, 10);
    count = strtoull(argv[4], NULL, 10);
    if (start_lba == 0 || count == 0) {
        fprintf(stderr, "start_lba / count 必须 > 0\n");
        return 2;
    }
    off_bytes = start_lba * 512u;

    /* —— ① 用 D0 的接口建分区（类型字节取自 stfs.h 的单一事实源）—— */
    memset(&t, 0, sizeof(t));
    memset(&p, 0, sizeof(p));
    p.start_lba = start_lba;
    p.count = count;
    p.type_byte = (unsigned char)STFS_MBR_TYPE_BYTE;
    p.bootable = 0;               /* 不可引导：本 FS 不做引导分区 */
    rc = d0_mbr_add_partition(&t, &p, &slot);
    printf("MKPART add rc=%d slot=%u\n", (int)rc, slot);
    if (rc != STFS_OK) {
        return 1;
    }
    rc = d0_mbr_generate(&t, mbr, sizeof(mbr));
    printf("MKPART generate rc=%d\n", (int)rc);
    if (rc != STFS_OK) {
        return 1;
    }

    /* —— ② 落盘：MBR + 零填充 + 卷体副本 + 尾部补齐到 4096 的整数倍 —— */
    fout = fopen(argv[2], "wb");
    if (fout == NULL) {
        fprintf(stderr, "建不出输出镜像：%s\n", argv[2]);
        return 1;
    }
    if (fwrite(mbr, 1, sizeof(mbr), fout) != sizeof(mbr)) {
        fprintf(stderr, "MBR 写出失败\n");
        fclose(fout);
        return 1;
    }
    if (!write_zeros(fout, sizeof(mbr), off_bytes)) {
        fprintf(stderr, "零填充失败\n");
        fclose(fout);
        return 1;
    }
    if (vol_d0) {
        /* —— 卷体不由现成镜像提供：分区区域**留空**，交给 D0 的格式化入口产出 ——
         * "留空"要真的落到镜像里（只记一个长度、不写字节，文件就还是 1 MiB：
         * 实测踩过这个坑——后续 `d0_mkfs --partition` 会因镜像太小而按偏移打开失败）。 */
        vol_bytes = count * 512u;
        if (!write_zeros(fout, off_bytes, off_bytes + vol_bytes)) {
            fprintf(stderr, "留空分区区域失败\n");
            fclose(fout);
            return 1;
        }
        printf("MKPART vol_source=d0-format(partition-left-empty) vol_bytes=%llu\n",
               (unsigned long long)vol_bytes);
    } else if (!copy_into(fout, off_bytes, argv[1], &vol_bytes)) {
        fclose(fout);
        return 1;
    }
    total = off_bytes + vol_bytes;
    if ((total % 4096u) != 0u) {
        uint64_t pad = 4096u - (total % 4096u);
        if (!write_zeros(fout, total, total + pad)) {
            fprintf(stderr, "尾部补齐失败\n");
            fclose(fout);
            return 1;
        }
        total += pad;
    }
    fclose(fout);

    if (vol_d0) {
        /* —— `--vol-d0` 的立论复核：分区体此刻**必须整段为零** ——
         * 否则"卷体由 D0 格式化入口产出"这句话就不成立（下面还会回读这一事实）。 */
        fout = fopen(argv[2], "rb");
        if (fout == NULL) {
            fprintf(stderr, "回读失败\n");
            return 1;
        }
        if (!read_all_zero(fout, off_bytes, vol_bytes)) {
            fprintf(stderr, "--vol-d0 要求分区体留空，但读到了非零字节\n");
            fclose(fout);
            return 1;
        }
        fclose(fout);
        printf("MKPART vol_zero_before_d0format=1 part_bytes=%llu\n",
               (unsigned long long)vol_bytes);
    }

    /* —— ③ 回读复核：解析的是**刚落盘的字节**，不是内存里的表 —— */
    fout = fopen(argv[2], "rb");
    if (fout == NULL || fread(rd, 1, sizeof(rd), fout) != sizeof(rd)) {
        fprintf(stderr, "回读失败\n");
        if (fout != NULL) {
            fclose(fout);
        }
        return 1;
    }
    if (fseek(fout, 512, SEEK_SET) != 0 || fread(sec1, 1, sizeof(sec1), fout) != sizeof(sec1)) {
        fprintf(stderr, "回读 LBA1 失败\n");
        fclose(fout);
        return 1;
    }
    fclose(fout);

    memset(&back, 0, sizeof(back));
    rc = d0_disk_classify(rd, sizeof(rd), sec1, sizeof(sec1), &kind);
    printf("MKPART classify rc=%d kind=%d\n", (int)rc, (int)kind);
    if (rc != STFS_OK || kind != D0_TABLE_MBR) {
        return 1;
    }
    rc = d0_mbr_parse(rd, sizeof(rd), &back);
    printf("MKPART parse rc=%d count=%u protective=%d\n",
           (int)rc, d0_mbr_partition_count(&back), (int)d0_mbr_is_protective(&back));
    if (rc != STFS_OK || d0_mbr_partition_count(&back) != 1u) {
        return 1;
    }
    printf("MKPART part0 start_lba=%llu count_sectors=%llu type=%u bootable=%u\n",
           (unsigned long long)back.parts[0].start_lba,
           (unsigned long long)back.parts[0].count,
           (unsigned)back.parts[0].type_byte,
           (unsigned)back.parts[0].bootable);
    printf("MKPART vol_bytes=%llu off_bytes=%llu total_bytes=%llu blocks4096=%llu\n",
           (unsigned long long)vol_bytes, (unsigned long long)off_bytes,
           (unsigned long long)total, (unsigned long long)(total / 4096u));

    if (back.parts[0].start_lba != start_lba || back.parts[0].count != count ||
        back.parts[0].type_byte != (unsigned char)STFS_MBR_TYPE_BYTE) {
        fprintf(stderr, "回读与写入不一致\n");
        return 1;
    }
    printf("MKPART OK start_lba=%llu count_sectors=%llu type=%u vol_source=%s\n",
           (unsigned long long)start_lba, (unsigned long long)count,
           (unsigned)STFS_MBR_TYPE_BYTE,
           vol_d0 ? "d0-format" : "vol.img");
    return 0;
}
