/*
 * d0_mkfs_gpt_locate.c — --partition --table gpt 的按 GPT 定位（从 tools/d0_mkfs.c 拆出；
 * 纯搬移，判据与文案逐字不变）。
 * ============================================================================
 * 为什么也独立：它是只读的一段（一个字节都不写），唯一的出口是 mk_find_partition_gpt()，
 * 与写后自证同族（都在判「盘上 GPT 那套字节对不对」）但职责相反：一个验刚写的，一个验已有的。
 * 拆出后 d0_mkfs.c 只留调用点。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_mkfs_gpt_locate.h"
#include "d0_mkfs_gpt_proof.h"   /* mk_le32/mk_le64/mk_crc32_ieee（工具内共享） */
#include "d0_geometry.h"         /* d0_geometry_gpt_layout_bs()：GPT 摆位的唯一推导点 */

#include <stdio.h>
#include <string.h>

/* 条目数组的原始字节（d0_gpt_parse 只**读**它们；两套各 128 条 × 128 B = 16 KiB）。
 * 静态而非栈：4Kn 上条目数组按设备块落盘，16 KiB 放栈会吃掉默认栈的一大半。 */
static uint8_t g_gpt_pe[D0_MAX_PARTITIONS * D0_GPT_ENTRY_BYTES];
static uint8_t g_gpt_be[D0_MAX_PARTITIONS * D0_GPT_ENTRY_BYTES];

/** GPT 表头按规范自证：签名 + HeaderSize == 92 + CRC32(IEEE) 与第 16 字节处一致。 */
static int mk_gpt_header_ok(const uint8_t *hdr)
{
    uint8_t tmp[D0_GPT_HEADER_BYTES];
    uint32_t stored;

    if (d0_gpt_signature_ok(hdr, D0_GPT_HEADER_BYTES) == 0) {
        return 0;
    }
    if (mk_le32(hdr + D0_GPT_OFF_HEADER_SIZE) != D0_GPT_HEADER_BYTES) {
        return 0;
    }
    memcpy(tmp, hdr, sizeof(tmp));
    stored = mk_le32(hdr + D0_GPT_OFF_HEADER_CRC);
    memset(tmp + D0_GPT_OFF_HEADER_CRC, 0, 4u);
    return (mk_crc32_ieee(tmp, sizeof(tmp)) == stored) ? 1 : 0;
}

/** 从**裸设备**读 nsect 个 512 B 扇区（lba 是 512 B 单位）。 */
static stfs_status_t mk_read_raw(stfs_sp_device_t *dev, uint32_t io_timeout_ms,
                                 uint64_t lba, uint32_t nsect, uint8_t *buf)
{
    uint32_t done = 0u, timed_out = 0u;
    stfs_status_t rc = dev->read_sectors(dev, lba, nsect, buf, io_timeout_ms, &done, &timed_out);

    if (rc != STFS_OK) {
        return rc;
    }
    if (done != nsect || timed_out != 0u) {
        return STFS_ERR_CORRUPT;
    }
    return STFS_OK;
}

/**
 * `--partition --table gpt`：**按 GPT 定位**盘上已有的分区（本函数**只读**，一个字节都不写）。
 *
 * 与 MBR 路径的关系：mk_find_partition() 的护栏（"LBA1 有合法 GPT 且 MBR 里没有 StFS 分区
 * ⇒ 不按 GPT 定位"）**保留不动** —— 判据没有放宽，只是操作者显式 --table gpt 时才走本函数。
 * 为什么需要：R6/F2 起 `--table gpt` **默认**写 Microsoft basic data GUID（EBD0A0A2-…），
 * Windows 会把它当普通数据分区读/问（读卷首则得到 v3 STFSHEAD 合规数据）；StFS 自身标识放
 * GPT 分区名 `StFS:<label>` 与唯一 GUID（`stfs-gpt-partition:` 命名空间）。MBR 侧 0x7F 仍不动。
 * 若要让 Windows 自己建 GPT 分区、我们只往那个分区里写 StFS（"Windows 建分区 + 我们的 FSD 认领挂载"
 * 这条链路），就必须能**按 GPT 定位**已存在的分区。legacy 私有 StFS GUID（13073c46-…）需显式
 * `--gpt-type stfs`（仅兼容/测试用，非默认）；它不改 D0 包的格式常量（AC-D0.16 不受影响）。
 *
 * 全 fail-closed（任一不过就拒写），六类拒绝**各自可辨**（不合并成一个码）：
 *   ① LBA1 无 "EFI PART"            ⇒ NOT_SUPPORTED（签名坏）
 *   ② 表头 CRC / HeaderSize 坏       ⇒ CORRUPT
 *   ③ 条目数组 CRC 坏                ⇒ INTEGRITY_UNCERTAIN
 *   ④ 备份表缺失                     ⇒ NOT_FOUND
 *   ⑤ 主备不一致                     ⇒ D0_ERR_BACKUP_MISMATCH
 *   ⑥ 没有完全匹配的分区 / 越界       ⇒ NOT_FOUND / INVALID_ARG
 *
 * 单位：命令行 --start-lba / --count-sectors 是 **512 B FS 扇区**；GPT 条目里是**设备 LBA**。
 * 换算点只有本函数（mul = 设备块 / 512，不成块直接拒，**绝不自动取整**）。
 * 类型**不做强校验**（只要求条目非空 ⇒ d0_gpt_get_partitions() 已滤掉全 0 槽）：
 * 用我们自己的 GUID 当判据会把"Windows 建的基本数据分区"挡在门外，正是本功能要支持的场景。
 */
stfs_status_t mk_find_partition_gpt(const mk_gpt_locate_io_t *io, uint64_t disk_sectors,
                                    uint64_t want_start, uint64_t want_count,
                                    int have_count, uint64_t *out_start,
                                    uint64_t *out_count)
{
    uint8_t hdr_blk[MK_MAX_DEVICE_BLOCK];
    uint8_t bhdr_blk[MK_MAX_DEVICE_BLOCK];
    d0_gpt_layout_t lay;
    d0_partition_t parts[D0_MAX_PARTITIONS];
    uint32_t mul;
    uint32_t entry_count;
    uint32_t entry_sectors;
    uint32_t n = 0u;
    uint32_t k;
    uint64_t total_dev;
    uint64_t want_dev_start;
    uint64_t want_dev_count = 0u;
    size_t entry_bytes;
    stfs_status_t rc;

    /* ① 设备块大小：与 mk_write_gpt() 同一条判据（实测值、2 的幂、在支持范围内）。 */
    if (io->device_block_size < STFS_ST_SECTOR_BYTES ||
        io->device_block_size > MK_MAX_DEVICE_BLOCK ||
        (io->device_block_size & (io->device_block_size - 1u)) != 0u) {
        fprintf(stderr, "gpt-locate: 设备块大小不可用（%u B）⇒ 拒（不猜几何）\n",
                (unsigned)io->device_block_size);
        return STFS_ERR_INVALID_ARG;
    }
    mul = io->device_block_size / (uint32_t)STFS_ST_SECTOR_BYTES;
    if (disk_sectors == 0u || (disk_sectors % (uint64_t)mul) != 0u) {
        fprintf(stderr, "gpt-locate: 容量 %llu×512 B 不是设备块 %u B 的整数倍 ⇒ 拒（不截断）\n",
                (unsigned long long)disk_sectors, (unsigned)io->device_block_size);
        return STFS_ERR_INVALID_ARG;
    }
    total_dev = disk_sectors / (uint64_t)mul;
    if (total_dev < 34u) {
        fprintf(stderr, "gpt-locate: 盘太小（%llu 设备 LBA）⇒ 拒\n",
                (unsigned long long)total_dev);
        return STFS_ERR_INVALID_ARG;
    }
    /* 命令行单位：512 B 扇区 ⇒ 设备 LBA。不成块 = 操作者的数与盘上布局对不上，**不取整**。 */
    if ((want_start % (uint64_t)mul) != 0u) {
        fprintf(stderr, "gpt-locate: --start-lba %llu（512 B 单位）不是设备块 %u B 的整数倍"
                        " ⇒ 拒（绝不自动取整）\n",
                (unsigned long long)want_start, (unsigned)io->device_block_size);
        return STFS_ERR_ALIGN_INVALID;
    }
    want_dev_start = want_start / (uint64_t)mul;
    if (have_count != 0) {
        if ((want_count % (uint64_t)mul) != 0u) {
            fprintf(stderr, "gpt-locate: --count-sectors %llu（512 B 单位）不是设备块 %u B 的整数倍"
                            " ⇒ 拒（绝不自动取整）\n",
                    (unsigned long long)want_count, (unsigned)io->device_block_size);
            return STFS_ERR_ALIGN_INVALID;
        }
        want_dev_count = want_count / (uint64_t)mul;
    }

    /* ② 主表头：设备 LBA 1（512 B 单位 = 1×mul）。读**整个设备块**交给解析器。 */
    rc = mk_read_raw(io->dev, io->io_timeout_ms, (uint64_t)mul, mul, hdr_blk);
    if (rc != STFS_OK) {
        fprintf(stderr, "gpt-locate: 读主 GPT 表头失败（rc=%d）\n", (int)rc);
        return rc;
    }
    if (d0_gpt_signature_ok(hdr_blk, D0_GPT_HEADER_BYTES) == 0) {
        fprintf(stderr, "gpt-locate: LBA1 没有 \"EFI PART\" 签名 ⇒ **GPT 头签名坏**（拒写）\n");
        return STFS_ERR_NOT_SUPPORTED;
    }
    entry_count = mk_le32(hdr_blk + 80u);        /* GPT 表头 EntryCount 偏移 80 */
    if (entry_count == 0u || entry_count > D0_MAX_PARTITIONS) {
        fprintf(stderr, "gpt-locate: 表头条目数 %u 非法（1..%u）⇒ 拒\n",
                (unsigned)entry_count, (unsigned)D0_MAX_PARTITIONS);
        return STFS_ERR_INVALID_ARG;
    }
    entry_bytes = (size_t)entry_count * (size_t)D0_GPT_ENTRY_BYTES;
    entry_sectors = (uint32_t)((entry_bytes + (size_t)STFS_ST_SECTOR_BYTES - 1u) /
                               (size_t)STFS_ST_SECTOR_BYTES);

    /* ③ 摆位：**唯一推导点**在 D0（本工具不重写公式）。 */
    memset(&lay, 0, sizeof(lay));
    rc = d0_geometry_gpt_layout_bs(total_dev, entry_count, io->device_block_size, &lay);
    if (rc != STFS_OK) {
        fprintf(stderr, "gpt-locate: GPT 摆位推导失败（rc=%d）：total_dev=%llu 块=%u B 条目=%u\n",
                (int)rc, (unsigned long long)total_dev, (unsigned)io->device_block_size,
                (unsigned)entry_count);
        return rc;
    }
    /* 盘上自称的摆位必须与推导一致（不一致 = 表头字段与盘上字节位置对不上）。 */
    {
        uint64_t pe_lba = (uint64_t)mk_le32(hdr_blk + 72u) |
                          ((uint64_t)mk_le32(hdr_blk + 76u) << 32);
        uint64_t bh_lba = (uint64_t)mk_le32(hdr_blk + 32u) |   /* AlternateLBA */
                          ((uint64_t)mk_le32(hdr_blk + 36u) << 32);

        if (pe_lba != lay.primary_entry_lba || bh_lba != lay.backup_header_lba) {
            fprintf(stderr, "gpt-locate: 表头摆位（主条目@%llu 备份头@%llu）与 D0 推导"
                            "（@%llu @%llu）不一致 ⇒ 拒（表头字段与盘上字节位置对不上）\n",
                    (unsigned long long)pe_lba, (unsigned long long)bh_lba,
                    (unsigned long long)lay.primary_entry_lba,
                    (unsigned long long)lay.backup_header_lba);
            return STFS_ERR_CORRUPT;
        }
    }

    /* ④ 主条目数组 / 备份条目数组 / 备份表头（全部按**设备 LBA × mul** 读）。 */
    rc = mk_read_raw(io->dev, io->io_timeout_ms, lay.primary_entry_lba * (uint64_t)mul, entry_sectors, g_gpt_pe);
    if (rc != STFS_OK) {
        fprintf(stderr, "gpt-locate: 读主条目数组失败（rc=%d）\n", (int)rc);
        return rc;
    }
    rc = mk_read_raw(io->dev, io->io_timeout_ms, lay.backup_entry_lba * (uint64_t)mul, entry_sectors, g_gpt_be);
    if (rc != STFS_OK) {
        fprintf(stderr, "gpt-locate: 读备份条目数组失败（rc=%d）\n", (int)rc);
        return rc;
    }
    rc = mk_read_raw(io->dev, io->io_timeout_ms, lay.backup_header_lba * (uint64_t)mul, mul, bhdr_blk);
    if (rc != STFS_OK) {
        fprintf(stderr, "gpt-locate: 读备份 GPT 表头失败（rc=%d）⇒ **备份表缺失**，拒\n", (int)rc);
        return STFS_ERR_NOT_FOUND;
    }

    /* ⑤ 规范校验（UEFI：CRC32/IEEE）。**不用** D0 的 d0_gpt_parse()：它按 CRC32C 校验，
     * 而 Windows/UEFI 建的真 GPT 是 IEEE CRC32（实测 2026-11-27：样本表头存的 0xbdcfde06
     * = IEEE CRC32）⇒ 用 D0 解析器读真 GPT 必然报 CRC 不符。此处按规范自证。 */
    if (mk_gpt_header_ok(hdr_blk) == 0) {
        fprintf(stderr, "gpt-locate: 主表头 CRC/签名/HeaderSize 不符规范 ⇒ **GPT 头坏**（拒写）\n");
        return STFS_ERR_CORRUPT;
    }
    if (mk_gpt_header_ok(bhdr_blk) == 0) {
        fprintf(stderr, "gpt-locate: 备份表头 CRC/签名不符 ⇒ **备份不一致/损坏**（拒写）\n");
        return STFS_ERR_NOT_FOUND;
    }
    {
        uint32_t j;
        uint64_t p_my = mk_le64(hdr_blk + D0_GPT_OFF_MY_LBA);
        uint64_t p_alt = mk_le64(hdr_blk + D0_GPT_OFF_ALT_LBA);
        uint64_t b_my = mk_le64(bhdr_blk + D0_GPT_OFF_MY_LBA);
        uint64_t b_alt = mk_le64(bhdr_blk + D0_GPT_OFF_ALT_LBA);
        uint64_t p_ent = mk_le64(hdr_blk + D0_GPT_OFF_ENTRY_LBA);
        uint64_t b_ent = mk_le64(bhdr_blk + D0_GPT_OFF_ENTRY_LBA);
        uint32_t b_cnt = mk_le32(bhdr_blk + D0_GPT_OFF_ENTRY_COUNT);
        uint32_t b_sz = mk_le32(bhdr_blk + D0_GPT_OFF_ENTRY_SIZE);

        /* 主备必须"同一套值"：My/Alt 对调、条目区对调、条目数与尺寸相同。 */
        if (p_my != lay.primary_header_lba || b_my != lay.backup_header_lba ||
            p_alt != lay.backup_header_lba || b_alt != lay.primary_header_lba ||
            p_ent != lay.primary_entry_lba || b_ent != lay.backup_entry_lba ||
            b_cnt != entry_count ||
            b_sz != D0_GPT_ENTRY_BYTES ||
            mk_le32(hdr_blk + D0_GPT_OFF_ENTRY_SIZE) != D0_GPT_ENTRY_BYTES ||
            mk_le64(hdr_blk + D0_GPT_OFF_FIRST_USABLE) != lay.usable.first_usable_lba ||
            mk_le64(hdr_blk + D0_GPT_OFF_LAST_USABLE) != lay.usable.last_usable_lba ||
            mk_le64(bhdr_blk + D0_GPT_OFF_FIRST_USABLE) != lay.usable.first_usable_lba ||
            mk_le64(bhdr_blk + D0_GPT_OFF_LAST_USABLE) != lay.usable.last_usable_lba ||
            memcmp(hdr_blk + D0_GPT_OFF_DISK_GUID, bhdr_blk + D0_GPT_OFF_DISK_GUID, 16u) != 0) {
            fprintf(stderr, "gpt-locate: 主/备表头**不一致**（My/Alt/条目区/可用区/DiskGUID）"
                            " ⇒ **备份不一致**（拒写）\n");
            return STFS_ERR_NOT_FOUND;
        }
        /* 条目数组 CRC（IEEE）+ 两份条目数组逐字节相同。 */
        if (mk_crc32_ieee(g_gpt_pe, entry_bytes) !=
                mk_le32(hdr_blk + D0_GPT_OFF_ENTRY_ARRAY_CRC) ||
            mk_crc32_ieee(g_gpt_be, entry_bytes) !=
                mk_le32(bhdr_blk + D0_GPT_OFF_ENTRY_ARRAY_CRC) ||
            memcmp(g_gpt_pe, g_gpt_be, entry_bytes) != 0) {
            fprintf(stderr, "gpt-locate: 条目数组 CRC 不符或主备条目不同 ⇒ **备份不一致**（拒写）\n");
            return STFS_ERR_INTEGRITY_UNCERTAIN;
        }
        (void)j;
    }

    /* ⑥ 取非空分区描述（类型 GUID 全 0 = 未使用槽，UEFI 规范）。 */
    memset(parts, 0, sizeof(parts));
    n = 0u;
    for (k = 0u; k < entry_count; ++k) {
        const uint8_t *e = g_gpt_pe + (size_t)k * (size_t)D0_GPT_ENTRY_BYTES;
        uint64_t first;
        uint64_t last;
        int empty = 1;
        uint32_t j;

        for (j = 0u; j < 16u; ++j) {
            if (e[D0_GPT_ENTRY_OFF_TYPE_GUID + j] != 0u) {
                empty = 0;
            }
        }
        if (empty != 0) {
            continue;
        }
        first = mk_le64(e + D0_GPT_ENTRY_OFF_FIRST_LBA);
        last = mk_le64(e + D0_GPT_ENTRY_OFF_LAST_LBA);
        if (last < first) {
            fprintf(stderr, "gpt-locate: 分区项 %u 的末 LBA (%llu) 小于起始 (%llu) ⇒ 盘上状态可疑，拒\n",
                    (unsigned)k, (unsigned long long)last, (unsigned long long)first);
            return STFS_ERR_CORRUPT;
        }
        parts[n].start_lba = first;
        parts[n].count = last - first + 1u;
        memcpy(parts[n].type_guid, e + D0_GPT_ENTRY_OFF_TYPE_GUID, 16u);
        parts[n].present = 1u;
        n += 1u;
        if (n >= D0_MAX_PARTITIONS) {
            break;
        }
    }
    printf("gpt-locate: 条目数=%u 非空分区=%u 可用区=[%llu,%llu]（设备 LBA）块=%u B 比=%u\n",
           (unsigned)entry_count, (unsigned)n,
           (unsigned long long)lay.usable.first_usable_lba,
           (unsigned long long)lay.usable.last_usable_lba,
           (unsigned)io->device_block_size, (unsigned)mul);

    /* ⑦ 完全匹配（起始必填；长度给了就必须一致）。 */
    for (k = 0u; k < n; ++k) {
        if (parts[k].start_lba != want_dev_start) {
            continue;
        }
        if (have_count != 0 && parts[k].count != want_dev_count) {
            continue;
        }
        /* ⑧ 必须落在 GPT 可用区之内（含两端）：越界 ⇒ 拒写（绝不截断）。 */
        if (parts[k].start_lba < lay.usable.first_usable_lba ||
            (parts[k].start_lba + parts[k].count - 1u) > lay.usable.last_usable_lba) {
            fprintf(stderr, "gpt-locate: 分区 [%llu,%llu]（设备 LBA）越出 GPT 可用区"
                            " [%llu,%llu] ⇒ 拒（不截断）\n",
                    (unsigned long long)parts[k].start_lba,
                    (unsigned long long)(parts[k].start_lba + parts[k].count - 1u),
                    (unsigned long long)lay.usable.first_usable_lba,
                    (unsigned long long)lay.usable.last_usable_lba);
            return STFS_ERR_INVALID_ARG;
        }
        *out_start = parts[k].start_lba * (uint64_t)mul;
        *out_count = parts[k].count * (uint64_t)mul;
        printf("part: gpt slot=%u start_lba=%llu count_sectors=%llu"
               "（设备 LBA %llu+%llu；命令行%s）\n",
               (unsigned)k, (unsigned long long)*out_start, (unsigned long long)*out_count,
               (unsigned long long)parts[k].start_lba, (unsigned long long)parts[k].count,
               (have_count != 0) ? " start/count 完全匹配" : " 只校验了 start（未给 --count-sectors）");
        return STFS_OK;
    }
    if (have_count != 0) {
        fprintf(stderr, "gpt-locate: GPT 里没有 start_lba=%llu count_sectors=%llu 的**完全匹配**项"
                        "（共 %u 个非空分区）⇒ 拒写（不猜位置）\n",
                (unsigned long long)want_start, (unsigned long long)want_count, (unsigned)n);
    } else {
        fprintf(stderr, "gpt-locate: GPT 里没有 start_lba=%llu 的分区（共 %u 个非空分区）"
                        " ⇒ 拒写（不猜位置）\n",
                (unsigned long long)want_start, (unsigned)n);
    }
    return STFS_ERR_NOT_FOUND;
}
