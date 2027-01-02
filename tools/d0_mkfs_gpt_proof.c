/*
 * d0_mkfs_gpt_proof.c — GPT 写后自证（从 tools/d0_mkfs.c 拆出；纯搬移，逻辑与文案逐字不变）
 * ============================================================================
 * 为什么独立成文件：这块是「读完盘 → 独立复算 → 交给 D0 的公开判据 → 分类打印」的完整一段，
 * 边界只在一个入口（mk_gpt_postwrite_proof()）；留在 d0_mkfs.c 里让那个文件越过体积预算，
 * 而它又天然只有这几条判据，没有理由继续和命令解析/写路径挤在一个翻译单元里。
 *
 * 判据与拒绝分类的完整理由见下面各函数的注释（原注释原样搬过来，没有改写）。
 * 与 d0_mkfs.c 的分工：本文件只做回读/复核/话术；写盘仍全在 mk_write_exact()（d0_mkfs.c）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_mkfs_gpt_proof.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** 小端 32 位读（本文件只这一个用途，故不引 helper 层）。 */
uint32_t mk_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}


/** 小端 64 位读。 */
uint64_t mk_le64(const uint8_t *p)
{
    return ((uint64_t)mk_le32(p)) | ((uint64_t)mk_le32(p + 4u) << 32);
}

/* UEFI 规范用的是 **CRC32（IEEE 802.3，反射多项式 0xEDB88320）**，不是 CRC32C。
 *
 * 为什么本文件自带一份：D0 的 d0_gpt_parse() 目前用 stfs_sp_crc32c() 校验 GPT
 * （d0_part_table.c:288/331/455），而 Windows/UEFI 建的真 GPT 用的是 IEEE CRC32
 * ⇒ 拿 D0 的解析器读**真 GPT** 必然报 CRC 不符（实测 2026-11-27：样本 `w11-sata` 的表头
 * 存 0xbdcfde06，正是 IEEE CRC32；CRC32C 算出来是 0xf3d3f23b）。本工具要在真 GPT 上定位，
 * 故按规范自己算这一份。
 *
 * ★ 2026-11-27 后续：D0 的 `d0_part_table.c` **已修**（内部 `d0_gpt_crc32()` 按规范）。
 *   本工具这份**有意保留**、不去调 D0 的解析器 —— 本工具是**验收面**，用被测对象自己的
 *   解析器来证明它读得对，就成了"自己验自己"（这正是那个 bug 活下来的原因）。
 *   两份实现独立、同规范：一方错，另一方必须报红。 */
uint32_t mk_crc32_ieee(const uint8_t *buf, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    uint32_t b;

    for (i = 0u; i < len; ++i) {
        crc ^= (uint32_t)buf[i];
        for (b = 0u; b < 8u; ++b) {
            crc = (crc >> 1) ^ (UINT32_C(0xEDB88320) &
                                (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return ~crc;
}

/* ==========================================================================
 * GPT **写后自证**：回读盘上四段字节 → `d0_gpt_verify_mirror()`（唯一判据）
 * --------------------------------------------------------------------------
 * 修前这里的最后一道判据是「备份表头回读 == 刚写的那个缓冲区」：它只证明**那一个**
 * 设备块落下了，证明不了主/备两套表互为镜像 —— 备份条目数组写坏、备份表头字段写错、
 * 两侧被同向写坏，全都不在判据里。于是 `d0_mkfs --table gpt` 报 D0_MKFS_OK，而盘上
 * 的备份 GPT 已经是坏的（GPT 的全部冗余价值就在主备互为镜像，`AC-D0.10`）。
 *
 * 判据 = D0 的公开面 `d0_gpt_verify_mirror()`（`D0-卷与分区管理/d0_part_table.c:624`）。
 * 为什么必须**回读**而不是拿内存里的 `t` 判：拿生成表跟自己比恒真 —— 那是「自己验
 * 自己」，正是这条缺陷活下来的原因（本仓纪律：不信自报，**盘上字节**才算证据）。
 *
 * 判据之外的**拒绝分类**（人定三条：哪个 LBA、哪个 CRC、主备哪个不一致）：
 *   · 表头：打印主/备各自解析出的 MyLBA/AlternateLBA/PartitionEntryLBA/可用区，
 *     再指出**首个不同字节**的偏移与字段名；
 *   · 条目数组：指出 条目# / 条目内偏移 / 字段名 / 两侧各自的设备 LBA 与盘上字节偏移；
 *   · CRC：按 UEFI 规范（IEEE CRC32，本文件 `mk_crc32_ieee()` **独立**复算）逐侧打印
 *     存值与复算值。这一条**不是重复判据**：主备被**同向**写坏时镜像成立、CRC 不成立，
 *     而「镜像成立」不该被当成「表写得对」。
 * ========================================================================== */

/** GPT 表头字段名表（**只用于话术**，不参与判据）。 */
typedef struct mk_gpt_hdr_field {
    const char *name;
    uint32_t    off;
    uint32_t    width;
} mk_gpt_hdr_field_t;

static const mk_gpt_hdr_field_t MK_GPT_HDR_FIELDS[] = {
    { "Revision",                 D0_GPT_OFF_REVISION,         4u },
    { "HeaderSize",               D0_GPT_OFF_HEADER_SIZE,      4u },
    { "MyLBA",                    D0_GPT_OFF_MY_LBA,           8u },
    { "AlternateLBA",             D0_GPT_OFF_ALT_LBA,          8u },
    { "FirstUsableLBA",           D0_GPT_OFF_FIRST_USABLE,     8u },
    { "LastUsableLBA",            D0_GPT_OFF_LAST_USABLE,      8u },
    { "DiskGUID",                 D0_GPT_OFF_DISK_GUID,        D0_GUID_BYTES },
    { "PartitionEntryLBA",        D0_GPT_OFF_ENTRY_LBA,        8u },
    { "NumberOfPartitionEntries", D0_GPT_OFF_ENTRY_COUNT,      4u },
    { "SizeOfPartitionEntry",     D0_GPT_OFF_ENTRY_SIZE,       4u },
};

static const char *mk_gpt_hdr_field_name(uint32_t off)
{
    uint32_t i;

    for (i = 0u; i < sizeof(MK_GPT_HDR_FIELDS) / sizeof(MK_GPT_HDR_FIELDS[0]); i++) {
        if (off >= MK_GPT_HDR_FIELDS[i].off &&
            off < MK_GPT_HDR_FIELDS[i].off + MK_GPT_HDR_FIELDS[i].width) {
            return MK_GPT_HDR_FIELDS[i].name;
        }
    }
    return "（不属于主备一致性字段）";
}

static const char *mk_gpt_entry_field_name(uint32_t off)
{
    if (off < D0_GPT_ENTRY_OFF_UNIQUE_GUID) {
        return "TypeGUID";
    }
    if (off < D0_GPT_ENTRY_OFF_FIRST_LBA) {
        return "UniqueGUID";
    }
    if (off < D0_GPT_ENTRY_OFF_LAST_LBA) {
        return "FirstLBA";
    }
    if (off < D0_GPT_ENTRY_OFF_ATTRS) {
        return "LastLBA";
    }
    if (off < D0_GPT_ENTRY_OFF_NAME) {
        return "Attributes";
    }
    return "PartitionName";
}

/** 回读一段并**如实报告失败点**（读不回来 = 没有证据，绝不按「一致」处理）。 */
/** 回读一段：**读不回来 = 没有证据**，绝不按「一致」处理；预算按 2 倍自适应重试（有界）。
 *
 * 为什么要有重试：本机镜像路径的宿主 IO 会慢到超出单次预算（`e53f8ab` 的实测：16 KiB 写
 * 要 5–14 s）。预算只是「每次等多久」，**不是完整性判据**；读是幂等的 ⇒ 加预算再读一次是
 * 正当的（写路径 `mk_write_exact()` 同一口径），三次仍拿不到字节才拒 —— 并且如实报读数。 */
static int mk_gpt_read_region(stfs_sp_device_t *dev, uint32_t io_timeout_ms, uint64_t dev_lba,
                              uint32_t mul, uint32_t nsect, uint8_t *dst, const char *what)
{
    uint32_t budget = io_timeout_ms;
    uint32_t attempt;
    stfs_status_t last_rc = STFS_ERR_CORRUPT;
    uint32_t last_done = 0u, last_to = 0u;

    for (attempt = 0u; attempt < MK_WRITE_ATTEMPTS; attempt++) {
        uint32_t done = 0u, timed_out = 0u;
        stfs_status_t rc = dev->read_sectors(dev, dev_lba * (uint64_t)mul, nsect, dst,
                                               budget, &done, &timed_out);

        if (rc == STFS_OK && done == nsect && timed_out == 0u) {
            if (attempt != 0u) {
                printf("gpt: %s：回读第 %u 次拿到字节（设备 LBA %llu，%u 扇区，预算 %u ms）\n",
                       what, (unsigned)(attempt + 1u), (unsigned long long)dev_lba,
                       (unsigned)nsect, (unsigned)budget);
            }
            return 1;
        }
        last_rc = rc;
        last_done = done;
        last_to = timed_out;
        if (budget < MK_WRITE_BUDGET_MAX_MS) {
            budget = (budget > MK_WRITE_BUDGET_MAX_MS / 2u) ? MK_WRITE_BUDGET_MAX_MS
                                                           : budget * 2u;
        }
    }
    fprintf(stderr, "gpt: 写后自证**回读失败**：%s（设备 LBA %llu，%u 扇区）"
                    " rc=%d done=%u/%u timed_out=%u，%u 次尝试仍拿不到字节"
                    " ⇒ 没有证据就不许报成功（拒）\n",
            what, (unsigned long long)dev_lba, (unsigned)nsect, (int)last_rc,
            (unsigned)last_done, (unsigned)nsect, (unsigned)last_to,
            (unsigned)MK_WRITE_ATTEMPTS);
    return 0;
}

static uint32_t mk_gpt_hdr_crc(const uint8_t *h)
{
    uint8_t tmp[D0_GPT_HEADER_BYTES];

    memcpy(tmp, h, sizeof(tmp));
    memset(tmp + D0_GPT_OFF_HEADER_CRC, 0, 4u);   /* 规范：CRC 字段先清零再算 */
    return mk_crc32_ieee(tmp, sizeof(tmp));
}

/** 打印主/备表头的关键读数（拒绝时用来指认「主备哪个不一致」）。 */
static void mk_gpt_dump_headers(const d0_gpt_header_t *ph, const d0_gpt_header_t *bh)
{
    fprintf(stderr, "gpt:   表头读数 主{MyLBA=%llu AlternateLBA=%llu EntriesLBA=%llu Count=%u "
                    "Size=%u FirstUsable=%llu LastUsable=%llu}\n",
            (unsigned long long)mk_le64(ph->bytes + D0_GPT_OFF_MY_LBA),
            (unsigned long long)mk_le64(ph->bytes + D0_GPT_OFF_ALT_LBA),
            (unsigned long long)mk_le64(ph->bytes + D0_GPT_OFF_ENTRY_LBA),
            (unsigned)mk_le32(ph->bytes + D0_GPT_OFF_ENTRY_COUNT),
            (unsigned)mk_le32(ph->bytes + D0_GPT_OFF_ENTRY_SIZE),
            (unsigned long long)mk_le64(ph->bytes + D0_GPT_OFF_FIRST_USABLE),
            (unsigned long long)mk_le64(ph->bytes + D0_GPT_OFF_LAST_USABLE));
    fprintf(stderr, "gpt:   表头读数 备{MyLBA=%llu AlternateLBA=%llu EntriesLBA=%llu Count=%u "
                    "Size=%u FirstUsable=%llu LastUsable=%llu}\n",
            (unsigned long long)mk_le64(bh->bytes + D0_GPT_OFF_MY_LBA),
            (unsigned long long)mk_le64(bh->bytes + D0_GPT_OFF_ALT_LBA),
            (unsigned long long)mk_le64(bh->bytes + D0_GPT_OFF_ENTRY_LBA),
            (unsigned)mk_le32(bh->bytes + D0_GPT_OFF_ENTRY_COUNT),
            (unsigned)mk_le32(bh->bytes + D0_GPT_OFF_ENTRY_SIZE),
            (unsigned long long)mk_le64(bh->bytes + D0_GPT_OFF_FIRST_USABLE),
            (unsigned long long)mk_le64(bh->bytes + D0_GPT_OFF_LAST_USABLE));
}

/** 字段宽度（从字段表取；只用于话术）。 */
static uint32_t mk_gpt_field_width(uint32_t off)
{
    uint32_t i;

    for (i = 0u; i < sizeof(MK_GPT_HDR_FIELDS) / sizeof(MK_GPT_HDR_FIELDS[0]); i++) {
        if (MK_GPT_HDR_FIELDS[i].off == off) {
            return MK_GPT_HDR_FIELDS[i].width;
        }
    }
    return 0u;
}

/** 拒绝分类：按 `d0_gpt_consistency()` 的**同一顺序**指出第一处不一致。
 *
 * 判据已由 D0 下过（返回值就是结论）；本函数只负责「说清是哪里」：哪个 LBA、哪个字段/
 * 字节、哪个 CRC。**不许拿两个表头逐字节比** —— 主/备表头本来就合法地不同（MyLBA /
 * AlternateLBA / PartitionEntryLBA 不同 ⇒ 两个 HeaderCRC 也不同），逐字节比出来的第一处
 * 差异永远是 CRC 字段本身，等于什么都没说（2026-12-14 实测踩过：`be0` 的拒绝被错报成
 * 「表头偏移 16 不一致」）。故按 D0 的口径分类：地址类**互换**、内容类**相等**、
 * 条目数组**逐字节**。 */
static void mk_gpt_report_mismatch(const d0_gpt_table_t *rb, const d0_gpt_table_t *t,
                                   uint32_t mul, size_t need, stfs_status_t rc)
{
    const uint8_t *ph = rb->primary.bytes;
    const uint8_t *bh = rb->backup.bytes;
    uint64_t array_sectors = (uint64_t)(need / (size_t)STFS_ST_SECTOR_BYTES);
    size_t i;
    int found = 0;

    fprintf(stderr, "gpt: 写后自证**拒**：d0_gpt_verify_mirror()=%d（D0_ERR_BACKUP_MISMATCH=%d）"
                    " ⇒ 主/备**不互为镜像**\n", (int)rc, (int)D0_ERR_BACKUP_MISMATCH);
    mk_gpt_dump_headers(&rb->primary, &rb->backup);

    /* ① 地址类：MyLBA / AlternateLBA 必须**互换**。 */
    if (mk_le64(ph + D0_GPT_OFF_MY_LBA) != mk_le64(bh + D0_GPT_OFF_ALT_LBA)) {
        fprintf(stderr, "gpt:   不一致①（地址互换）：主.MyLBA=%llu 应等于 备.AlternateLBA=%llu"
                        "（实测不等；主表头@设备LBA 1 备表头@设备LBA %llu）\n",
                (unsigned long long)mk_le64(ph + D0_GPT_OFF_MY_LBA),
                (unsigned long long)mk_le64(bh + D0_GPT_OFF_ALT_LBA),
                (unsigned long long)t->backup_header_lba);
        found = 1;
    } else if (mk_le64(ph + D0_GPT_OFF_ALT_LBA) != mk_le64(bh + D0_GPT_OFF_MY_LBA)) {
        fprintf(stderr, "gpt:   不一致①（地址互换）：主.AlternateLBA=%llu 应等于 备.MyLBA=%llu"
                        "（实测不等；主表头@设备LBA 1 备表头@设备LBA %llu）\n",
                (unsigned long long)mk_le64(ph + D0_GPT_OFF_ALT_LBA),
                (unsigned long long)mk_le64(bh + D0_GPT_OFF_MY_LBA),
                (unsigned long long)t->backup_header_lba);
        found = 1;
    }
    /* ② 内容类：必须逐字段相等。 */
    if (found == 0) {
        static const uint32_t same_fields[] = {
            D0_GPT_OFF_REVISION, D0_GPT_OFF_HEADER_SIZE,
            D0_GPT_OFF_ENTRY_COUNT, D0_GPT_OFF_ENTRY_SIZE,
            D0_GPT_OFF_FIRST_USABLE, D0_GPT_OFF_LAST_USABLE,
        };
        uint32_t k;

        for (k = 0u; k < sizeof(same_fields) / sizeof(same_fields[0]); k++) {
            uint32_t off = same_fields[k];
            uint32_t w = mk_gpt_field_width(off);
            unsigned long long pv = (w == 4u) ? (unsigned long long)mk_le32(ph + off)
                                              : (unsigned long long)mk_le64(ph + off);
            unsigned long long bv = (w == 4u) ? (unsigned long long)mk_le32(bh + off)
                                              : (unsigned long long)mk_le64(bh + off);

            if (pv != bv) {
                fprintf(stderr, "gpt:   不一致②（内容类）：字段 %s 主=%llu 备=%llu"
                                "（主表头@设备LBA 1 备表头@设备LBA %llu）\n",
                        mk_gpt_hdr_field_name(off), pv, bv,
                        (unsigned long long)t->backup_header_lba);
                found = 1;
                break;
            }
        }
    }
    if (found == 0 &&
        memcmp(ph + D0_GPT_OFF_DISK_GUID, bh + D0_GPT_OFF_DISK_GUID, D0_GUID_BYTES) != 0) {
        fprintf(stderr, "gpt:   不一致②（内容类）：字段 DiskGUID 主备 16 字节不相等"
                        "（主表头@设备LBA 1 备表头@设备LBA %llu）\n",
                (unsigned long long)t->backup_header_lba);
        found = 1;
    }
    /* ③ 条目数组地址：两个 PartitionEntryLBA **合法地不同**，判据是各自与自己的位置自洽。 */
    if (found == 0) {
        uint64_t p_ent = mk_le64(ph + D0_GPT_OFF_ENTRY_LBA);
        uint64_t b_ent = mk_le64(bh + D0_GPT_OFF_ENTRY_LBA);
        uint64_t p_first = mk_le64(ph + D0_GPT_OFF_FIRST_USABLE);
        uint64_t b_my = mk_le64(bh + D0_GPT_OFF_MY_LBA);

        if (p_ent < 2u) {
            fprintf(stderr, "gpt:   不一致③（地址自洽）：主.EntriesLBA=%llu < 2（落在保护区）"
                            " ⇒ 主条目@设备LBA %llu\n",
                    (unsigned long long)p_ent,
                    (unsigned long long)t->primary_entry_lba);
            found = 1;
        } else if (p_ent + array_sectors > p_first) {
            fprintf(stderr, "gpt:   不一致③（地址自洽）：主.EntriesLBA=%llu + %llu 扇区 越过"
                            " 主.FirstUsableLBA=%llu ⇒ 主条目@设备LBA %llu\n",
                    (unsigned long long)p_ent, (unsigned long long)array_sectors,
                    (unsigned long long)p_first,
                    (unsigned long long)t->primary_entry_lba);
            found = 1;
        } else if (b_ent + array_sectors != b_my) {
            fprintf(stderr, "gpt:   不一致③（地址自洽）：备.EntriesLBA=%llu + %llu 扇区 ≠"
                            " 备.MyLBA=%llu ⇒ 备条目@设备LBA %llu\n",
                    (unsigned long long)b_ent, (unsigned long long)array_sectors,
                    (unsigned long long)b_my,
                    (unsigned long long)t->backup_entry_lba);
            found = 1;
        }
    }
    /* ④ 条目数组内容：逐字节（两侧各自的盘上位置一起给出）。 */
    for (i = 0u; found == 0 && i < need; i++) {
        if (rb->entries[0].bytes[i] != rb->backup_entries[0].bytes[i]) {
            size_t entry = i / (size_t)D0_GPT_ENTRY_BYTES;
            size_t off = i % (size_t)D0_GPT_ENTRY_BYTES;
            unsigned long long pe_byte =
                t->primary_entry_lba * (uint64_t)mul * (uint64_t)STFS_ST_SECTOR_BYTES +
                (unsigned long long)i;
            unsigned long long be_byte =
                t->backup_entry_lba * (uint64_t)mul * (uint64_t)STFS_ST_SECTOR_BYTES +
                (unsigned long long)i;

            fprintf(stderr, "gpt:   不一致④（条目内容）：条目#%u 条目内偏移 %u（字段 %s）"
                            " 主条目@设备LBA %llu（盘上字节 %llu）=0x%02X"
                            " 备条目@设备LBA %llu（盘上字节 %llu）=0x%02X\n",
                    (unsigned)entry, (unsigned)off, mk_gpt_entry_field_name((uint32_t)off),
                    (unsigned long long)t->primary_entry_lba, pe_byte,
                    (unsigned)rb->entries[0].bytes[i],
                    (unsigned long long)t->backup_entry_lba, be_byte,
                    (unsigned)rb->backup_entries[0].bytes[i]);
            found = 1;
            break;
        }
    }
    if (found == 0) {
        fprintf(stderr, "gpt:   表头字段与条目数组**逐字节都相等**，但判据仍判不一致 ⇒ "
                        "判据与分类口径分歧（不许静默：如实报，不猜）\n");
    }
}

/** 写后自证主体：回读四段 → `d0_gpt_verify_mirror()`（判据）→ 分类与 CRC 证据。 */
stfs_status_t mk_gpt_postwrite_proof(const d0_gpt_table_t *t, const mk_gpt_proof_io_t *io)
{
    static d0_gpt_table_t rb;              /* 条目数组 16 KiB×2：与 g_gpt_pe 同口径，不放栈 */
    static uint8_t scratch[D0_GPT_ENTRY_ARRAY_MIN_BYTES];
    uint8_t blk[MK_MAX_DEVICE_BLOCK];
    size_t need = (size_t)t->entry_count * (size_t)D0_GPT_ENTRY_BYTES;
    uint32_t ph_crc, bh_crc, pe_crc, be_crc;
    uint32_t ph_st, bh_st, pe_st, be_st;
    int bad = 0;
    stfs_status_t rc;

    if (need == 0u || need > sizeof(rb.entries)) {
        fprintf(stderr, "gpt: 写后自证的前提不成立（entry_count=%u ⇒ %u B 条目数组）⇒ 拒\n",
                (unsigned)t->entry_count, (unsigned)need);
        return STFS_ERR_INVALID_ARG;
    }
    memset(&rb, 0, sizeof(rb));
    rb.entry_count = t->entry_count;

    /* 四段回读：表头读**整个设备块**只取前 92 B（4Kn 上 LBA1 = 字节 4096，不是 512）。 */
    if (mk_gpt_read_region(io->dev, io->io_timeout_ms, 1u, io->mul, io->mul, blk,
                           "主 GPT 表头") == 0) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    memcpy(rb.primary.bytes, blk, D0_GPT_HEADER_BYTES);
    if (mk_gpt_read_region(io->dev, io->io_timeout_ms, t->primary_entry_lba, io->mul,
                           io->entry_sectors, scratch, "主 GPT 条目数组") == 0) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    memcpy(rb.entries, scratch, need);
    if (mk_gpt_read_region(io->dev, io->io_timeout_ms, t->backup_entry_lba, io->mul,
                           io->entry_sectors, scratch, "备份 GPT 条目数组") == 0) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    memcpy(rb.backup_entries, scratch, need);
    if (mk_gpt_read_region(io->dev, io->io_timeout_ms, t->backup_header_lba, io->mul, io->mul,
                           blk, "备份 GPT 表头") == 0) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    memcpy(rb.backup.bytes, blk, D0_GPT_HEADER_BYTES);

    /* ① 规范侧读数**先打出来**：无论判据结论如何，它都是「坏在哪」的证据（哪个 CRC）。 */
    ph_crc = mk_gpt_hdr_crc(rb.primary.bytes);
    bh_crc = mk_gpt_hdr_crc(rb.backup.bytes);
    pe_crc = mk_crc32_ieee(rb.entries[0].bytes, need);
    be_crc = mk_crc32_ieee(rb.backup_entries[0].bytes, need);
    ph_st = mk_le32(rb.primary.bytes + D0_GPT_OFF_HEADER_CRC);
    bh_st = mk_le32(rb.backup.bytes + D0_GPT_OFF_HEADER_CRC);
    pe_st = mk_le32(rb.primary.bytes + D0_GPT_OFF_ENTRY_ARRAY_CRC);
    be_st = mk_le32(rb.backup.bytes + D0_GPT_OFF_ENTRY_ARRAY_CRC);
    printf("gpt: 写后自证 CRC 复核（独立 IEEE CRC32 复算）：主表头 存=0x%08X 复算=0x%08X；"
           "备表头 存=0x%08X 复算=0x%08X；主条目 存=0x%08X 复算=0x%08X；"
           "备条目 存=0x%08X 复算=0x%08X\n",
           (unsigned)ph_st, (unsigned)ph_crc, (unsigned)bh_st, (unsigned)bh_crc,
           (unsigned)pe_st, (unsigned)pe_crc, (unsigned)be_st, (unsigned)be_crc);

    /* ② 判据：D0 的公开面（主/备互为镜像，`AC-D0.10`）。失败时**分类**，不笼统报错。 */
    rc = d0_gpt_verify_mirror(&rb);
    if (rc != STFS_OK) {
        mk_gpt_report_mismatch(&rb, t, io->mul, need, rc);
    }

    /* ③ 规范侧复核也拒：主备被**同向**写坏时镜像成立、CRC 不成立 —— 「镜像成立」不等于
     *   「表写得对」（两侧写同一份错字节，逐字节比是过的）。 */
    if (ph_crc != ph_st) {
        fprintf(stderr, "gpt: **主表头 CRC 不符**（表头@设备LBA 1）⇒ 拒：表头字节与它自己"
                        "记录的 CRC 对不上\n");
        bad = 1;
    }
    if (bh_crc != bh_st) {
        fprintf(stderr, "gpt: **备份表头 CRC 不符**（表头@设备LBA %llu）⇒ 拒\n",
                (unsigned long long)t->backup_header_lba);
        bad = 1;
    }
    if (pe_crc != pe_st) {
        fprintf(stderr, "gpt: **主条目数组 CRC 不符**（条目@设备LBA %llu）⇒ 拒\n",
                (unsigned long long)t->primary_entry_lba);
        bad = 1;
    }
    if (be_crc != be_st) {
        fprintf(stderr, "gpt: **备份条目数组 CRC 不符**（条目@设备LBA %llu）⇒ 拒\n",
                (unsigned long long)t->backup_entry_lba);
        bad = 1;
    }
    if (bad != 0) {
        return (rc != STFS_OK) ? rc : STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    if (rc != STFS_OK) {
        return rc;
    }
    printf("gpt: mirror_verify=OK（回读自证）：主表头@设备LBA 1 主条目@%llu 备条目@%llu"
           " 备表头@%llu 条目=%u\n",
           (unsigned long long)t->primary_entry_lba, (unsigned long long)t->backup_entry_lba,
           (unsigned long long)t->backup_header_lba, (unsigned)t->entry_count);
    return STFS_OK;
}

/* ★负对照（**默认关，TEST-ONLY**）：`D0_SIM_BAD_BACKUP=be0|bh|both` 在**落盘之前**
 *   把备份那一份的 1 个字节故意写错（模拟「备表写坏了」）。存在的理由是判据②/③：
 *   没有它，「写坏了没人发现」这条只能靠嘴说 —— 有了它，同一条产品命令就能拿出
 *   「备表坏 ⇒ 仍报 OK」/「备表坏 ⇒ 拒并指出坏在哪」两种读数。
 *   注意：它只改**将要写到盘上的缓冲区**（不是事后去戳镜像），所以盘上那一个字节
 *   是这条命令自己写下去的，与「设备把备份写坏了」是同一类故障。 */
stfs_status_t mk_gpt_sim_bad_backup(d0_gpt_table_t *t)
{
    const char *sim = getenv("D0_SIM_BAD_BACKUP");

    if (sim != NULL && sim[0] != '\0') {
        if (strcmp(sim, "be0") == 0 || strcmp(sim, "both") == 0) {
            t->backup_entries[0].bytes[0] ^= 0x01u;
            printf("TEST-ONLY: D0_SIM_BAD_BACKUP=%s ⇒ 备份条目数组 条目#0 偏移 0（TypeGUID）"
                   "故意写坏 1 字节（备条目@设备 LBA %llu）\n", sim,
                   (unsigned long long)t->backup_entry_lba);
            if (strcmp(sim, "both") == 0) {
                t->entries[0].bytes[0] ^= 0x01u;   /* 主备**同向**写坏：镜像仍成立 ⇒ 只 CRC 抓得住 */
                printf("TEST-ONLY: D0_SIM_BAD_BACKUP=both ⇒ 主条目数组同一字节也写坏"
                       "（主条目@设备 LBA %llu）\n",
                       (unsigned long long)t->primary_entry_lba);
            }
        } else if (strcmp(sim, "bh") == 0) {
            t->backup.bytes[D0_GPT_OFF_LAST_USABLE] ^= 0x01u;
            printf("TEST-ONLY: D0_SIM_BAD_BACKUP=bh ⇒ 备份表头 偏移 %u（LastUsableLBA）"
                   "故意写坏 1 字节（备表头@设备 LBA %llu）\n",
                   (unsigned)D0_GPT_OFF_LAST_USABLE,
                   (unsigned long long)t->backup_header_lba);
        } else {
            fprintf(stderr, "D0_SIM_BAD_BACKUP=%s 不认识（只接受 be0|bh|both）"
                            " ⇒ 拒（不静默忽略）\n", sim);
            return STFS_ERR_INVALID_ARG;
        }
    }
    return STFS_OK;
}
