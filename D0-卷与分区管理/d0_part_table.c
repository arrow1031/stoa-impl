/*
 * d0_part_table.c — MBR / GPT 分区表的解析与生成（纯逻辑层实现）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。契约、边界与端序口径见同目录 `d0_part_table.h`。
 *
 * 三条纪律（本文件的每一行都受它们约束）：
 *   ① **不猜**：签名/CRC/长度/字段越界一律返回**可区分的明确错误码**，
 *      不返回"0 个分区"来代替失败；主备不一致**不静默选边**（`AC-D0.7` `.9` `.10`）。
 *   ② **端序单点**：显示序 ↔ 盘上序**只**调用 `d0_guid.c` 的两个入口；
 *      本文件内不得出现第二处转换（`AC-D0.5` 机器扫描）。
 *   ③ **两种 CRC 分清楚**（2026-11-27 修，实测缺陷）：
 *      · **GPT 结构**按 UEFI 规范用 **IEEE CRC32**（反射 0xEDB88320）—— 本文件自带一个
 *        `d0_gpt_crc32()`，见其上方注释；
 *      · **StFS 自己的结构**（总账/引导文件表/位图分片）仍用 **CRC32C**（包 20 的
 *        `stfs_sp_crc32c()`），那是我们自己的格式，与 UEFI 无关。
 *      修前 GPT 也走了 CRC32C ⇒ `d0_gpt_parse()` 读不了任何**真实** GPT，生成的也不合规。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_part_table.h"
#include "d0_guid.h"
#include "d0_geometry.h"
/* 注意：本文件**不**再用 `stfs_sp_crc32c()` —— GPT 结构按 UEFI 规范走 IEEE CRC32
 * （见下面的 `d0_gpt_crc32()`）。StFS 自有结构用 CRC32C 的地方在别的文件（40/50 等）。 */
#include "stfs_storage_layout.h"   /* STFS_ST_SECTOR_BYTES：FS 扇区字节数的唯一事实源 */

/* ------------------------------------------------------------------ 小端读写
 *
 * 盘上字段一律**显式**按小端读写（不依赖宿主端序、不依赖结构体填充）：
 * 这样"解析 → 生成"的往返是逐字节恒等的，且 `-Wall -Wextra -Werror` 下
 * 不会出现"靠 memcpy 搬结构体"这种随编译器浮动的写法。
 */

static uint16_t d0_rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}

static uint32_t d0_rd32(const uint8_t *p)
{
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t d0_rd64(const uint8_t *p)
{
    return (uint64_t)d0_rd32(p) | ((uint64_t)d0_rd32(p + 4u) << 32);
}

static void d0_wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void d0_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void d0_wr64(uint8_t *p, uint64_t v)
{
    d0_wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    d0_wr32(p + 4u, (uint32_t)(v >> 32));
}

static void d0_zfill(uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void d0_copy(uint8_t *dst, const uint8_t *src, size_t n)
{
    size_t i;
    for (i = 0u; i < n; ++i) {
        dst[i] = src[i];
    }
}

/* ------------------------------------------------------------------ MBR */

int32_t d0_mbr_signature_ok(const uint8_t *buf, size_t len)
{
    if (buf == NULL || len < D0_MBR_SECTOR_BYTES) {
        return 0;
    }
    if (buf[D0_MBR_OFF_SIGNATURE] != D0_MBR_SIGNATURE_LO) {
        return 0;
    }
    if (buf[D0_MBR_OFF_SIGNATURE + 1u] != D0_MBR_SIGNATURE_HI) {
        return 0;
    }
    return 1;
}

stfs_status_t d0_mbr_parse(const uint8_t *buf, size_t len, d0_mbr_table_t *out)
{
    uint32_t i;

    if (buf == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (len < D0_MBR_SECTOR_BYTES) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (d0_mbr_signature_ok(buf, len) == 0) {
        return STFS_ERR_CORRUPT;      /* 签名缺失/错误：不得返回"0 个分区" */
    }

    d0_zfill((uint8_t *)out, sizeof(*out));
    d0_copy(out->boot_code, buf + D0_MBR_OFF_BOOT_CODE, 440u);
    d0_copy(out->disk_signature, buf + D0_MBR_OFF_DISK_SIG, 4u);
    d0_copy(out->reserved, buf + D0_MBR_OFF_RESERVED, 2u);

    for (i = 0u; i < D0_MBR_MAX_PRIMARY; ++i) {
        const uint8_t *e = buf + D0_MBR_OFF_ENTRIES + (size_t)i * (size_t)D0_MBR_ENTRY_BYTES;
        d0_partition_t *p = &out->parts[i];
        uint32_t start = d0_rd32(e + D0_MBR_ENTRY_OFF_START_LBA);
        uint32_t cnt = d0_rd32(e + D0_MBR_ENTRY_OFF_COUNT);
        uint8_t type = e[D0_MBR_ENTRY_OFF_TYPE];

        /* 全零条目 = 空槽（**不是错误**，AC-D0.6 的负对照） */
        if (type == 0u) {
            p->present = 0u;
            continue;
        }
        if (cnt == 0u) {
            return STFS_ERR_INVALID_ARG;   /* 类型非 0 却零长度 */
        }
        /* 末 LBA 必须能在 32 位 LBA 域内表达；否则该区间在盘上"回绕"了 */
        if (((uint64_t)start + (uint64_t)cnt - 1u) > D0_MBR_LBA_MAX) {
            return STFS_ERR_INVALID_ARG;
        }
        p->start_lba = (uint64_t)start;
        p->count = (uint64_t)cnt;
        p->type_byte = type;
        p->bootable = ((e[D0_MBR_ENTRY_OFF_BOOT_FLAG] & D0_MBR_BOOTABLE_FLAG) != 0u) ? 1u : 0u;
        d0_copy(p->start_chs, e + D0_MBR_ENTRY_OFF_START_CHS, 3u);
        d0_copy(p->end_chs, e + D0_MBR_ENTRY_OFF_END_CHS, 3u);
        p->present = 1u;
        out->count += 1u;
    }
    return STFS_OK;
}

stfs_status_t d0_mbr_generate(const d0_mbr_table_t *t, uint8_t *buf, size_t cap)
{
    uint32_t i;
    uint32_t present = 0u;

    if (t == NULL || buf == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (cap < D0_MBR_SECTOR_BYTES) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (t->count > D0_MBR_MAX_PRIMARY) {
        return STFS_ERR_NOT_SUPPORTED;      /* 4 主分区上限（AC-D0.11） */
    }
    for (i = 0u; i < D0_MBR_MAX_PRIMARY; ++i) {
        if (t->parts[i].present != 0u) {
            present += 1u;
        }
    }
    if (present != t->count) {
        return STFS_ERR_INVALID_ARG;        /* 描述自相矛盾：不猜 */
    }

    d0_zfill(buf, D0_MBR_SECTOR_BYTES);
    d0_copy(buf + D0_MBR_OFF_BOOT_CODE, t->boot_code, 440u);
    d0_copy(buf + D0_MBR_OFF_DISK_SIG, t->disk_signature, 4u);
    d0_copy(buf + D0_MBR_OFF_RESERVED, t->reserved, 2u);

    for (i = 0u; i < D0_MBR_MAX_PRIMARY; ++i) {
        const d0_partition_t *p = &t->parts[i];
        uint8_t *e = buf + D0_MBR_OFF_ENTRIES + (size_t)i * (size_t)D0_MBR_ENTRY_BYTES;

        if (p->present == 0u) {
            continue;
        }
        if (p->count == 0u) {
            return STFS_ERR_INVALID_ARG;
        }
        if (p->start_lba > D0_MBR_LBA_MAX) {
            return STFS_ERR_INVALID_ARG;
        }
        if ((p->start_lba + p->count - 1u) > D0_MBR_LBA_MAX) {
            return STFS_ERR_INVALID_ARG;
        }
        e[D0_MBR_ENTRY_OFF_BOOT_FLAG] =
            (p->bootable != 0u) ? D0_MBR_BOOTABLE_FLAG : 0u;
        d0_copy(e + D0_MBR_ENTRY_OFF_START_CHS, p->start_chs, 3u);
        e[D0_MBR_ENTRY_OFF_TYPE] = p->type_byte;   /* 类型标识**由调用方传入**（AC-D0.16） */
        d0_copy(e + D0_MBR_ENTRY_OFF_END_CHS, p->end_chs, 3u);
        d0_wr32(e + D0_MBR_ENTRY_OFF_START_LBA, (uint32_t)p->start_lba);
        d0_wr32(e + D0_MBR_ENTRY_OFF_COUNT, (uint32_t)p->count);
    }
    buf[D0_MBR_OFF_SIGNATURE] = D0_MBR_SIGNATURE_LO;
    buf[D0_MBR_OFF_SIGNATURE + 1u] = D0_MBR_SIGNATURE_HI;
    return STFS_OK;
}

stfs_status_t d0_mbr_add_partition(d0_mbr_table_t *t, const d0_partition_t *p,
                                   uint32_t *out_slot)
{
    uint32_t i;
    uint32_t slot = D0_MBR_MAX_PRIMARY;

    if (t == NULL || p == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (t->count >= D0_MBR_MAX_PRIMARY) {
        return STFS_ERR_NOT_SUPPORTED;      /* 第 5 个主分区：明确报错（AC-D0.11） */
    }
    if (p->count == 0u || p->type_byte == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < D0_MBR_MAX_PRIMARY; ++i) {
        if (t->parts[i].present == 0u) {
            slot = i;
            break;
        }
    }
    if (slot == D0_MBR_MAX_PRIMARY) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    t->parts[slot] = *p;
    t->parts[slot].present = 1u;
    t->count += 1u;
    if (out_slot != NULL) {
        *out_slot = slot;
    }
    return STFS_OK;
}

uint32_t d0_mbr_partition_count(const d0_mbr_table_t *t)
{
    return (t == NULL) ? 0u : t->count;
}

int32_t d0_mbr_is_protective(const d0_mbr_table_t *t)
{
    uint32_t i;

    if (t == NULL) {
        return 0;
    }
    for (i = 0u; i < D0_MBR_MAX_PRIMARY; ++i) {
        if (t->parts[i].present != 0u &&
            t->parts[i].type_byte == D0_MBR_TYPE_PROTECTIVE) {
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ GPT */

/* ---------------------------------------------------------------- CRC32（UEFI）
 *
 * ★ 两种 CRC 在这里**必须分开**，不能混用（2026-11-27 修，实测缺陷）：
 *
 *   · **GPT 结构**（UEFI 规范定义的盘上格式）：表头与条目数组用 **IEEE CRC32**
 *     （反射多项式 `0xEDB88320`，初值/终值异或 `0xFFFFFFFF`）。规范原文写的是 "CRC32"，
 *     不是 CRC32C。实测：Windows `Initialize-Disk` 建的 GPT，表头存 `0xbdcfde06`，
 *     正是 IEEE CRC32；用 CRC32C 算出来是 `0xf3d3f23b`（两者不同）。
 *   · **StFS 自己的结构**（总账 88 B / 引导文件表 120 B / 位图分片 …）：仍是
 *     **CRC32C**（Castagnoli，包 20 的 `stfs_sp_crc32c()`）—— 那是我们自己的格式，
 *     与 UEFI 无关，**不要**跟着改。
 *
 * 修前的后果（两条都是硬的）：`d0_gpt_parse()` 读不了**任何真实 GPT**（外部生成器造的）；
 * 我们 `--whole-disk --table gpt` 生成的 GPT 也不合规范（Windows 不认）。
 *
 * 实现上**逐位**算（不建表）：本文件受"零全局可变状态"约束，256 项表要么占全局可变量、
 * 要么每次重建；GPT 只有 92 B 表头 + 最小 16 KiB 条目数组，逐位完全够用。
 */
static uint32_t d0_gpt_crc32(const uint8_t *buf, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    uint32_t b;

    for (i = 0u; i < len; ++i) {
        crc ^= (uint32_t)buf[i];
        for (b = 0u; b < 8u; ++b) {
            crc = (crc >> 1) ^ (UINT32_C(0xEDB88320) & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return ~crc;
}

int32_t d0_gpt_signature_ok(const uint8_t *header, size_t len)
{
    if (header == NULL || len < D0_GPT_HEADER_BYTES) {
        return 0;
    }
    return (d0_rd64(header + D0_GPT_OFF_SIGNATURE) == D0_GPT_SIGNATURE) ? 1 : 0;
}

/* 单侧表头的自校验（签名 / HeaderSize / 表头 CRC32（UEFI 规范）/ 条目尺寸与条目数）。 */
static stfs_status_t d0_gpt_verify_header(const uint8_t *h, size_t len)
{
    uint8_t tmp[D0_GPT_HEADER_BYTES];
    uint32_t stored, calc, epc, eps;

    if (h == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (len < D0_GPT_HEADER_BYTES) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (d0_rd64(h + D0_GPT_OFF_SIGNATURE) != D0_GPT_SIGNATURE) {
        return STFS_ERR_NOT_SUPPORTED;      /* 不是 GPT 表 */
    }
    if (d0_rd32(h + D0_GPT_OFF_HEADER_SIZE) != D0_GPT_HEADER_BYTES) {
        return STFS_ERR_CORRUPT;
    }
    d0_copy(tmp, h, D0_GPT_HEADER_BYTES);
    d0_wr32(tmp + D0_GPT_OFF_HEADER_CRC, 0u);      /* CRC 覆盖区间内该字段视为 0 */
    calc = d0_gpt_crc32(tmp, D0_GPT_HEADER_BYTES);
    stored = d0_rd32(h + D0_GPT_OFF_HEADER_CRC);
    if (calc != stored) {
        return STFS_ERR_CORRUPT;            /* 表头 CRC32 不符（与条目数组 CRC 可区分） */
    }
    eps = d0_rd32(h + D0_GPT_OFF_ENTRY_SIZE);
    if (eps != D0_GPT_ENTRY_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    epc = d0_rd32(h + D0_GPT_OFF_ENTRY_COUNT);
    if (epc == 0u || epc > D0_MAX_PARTITIONS) {
        return STFS_ERR_INVALID_ARG;
    }
    if (d0_rd64(h + D0_GPT_OFF_ENTRY_LBA) == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

static void d0_gpt_write_header(uint8_t *h, const d0_gpt_geom_t *geom,
                                uint64_t my_lba, uint64_t alt_lba, uint64_t entry_lba,
                                uint64_t first_usable, uint64_t last_usable,
                                uint32_t entry_count, uint32_t array_crc)
{
    uint8_t disk_guid[D0_GUID_BYTES];

    d0_zfill(h, D0_GPT_HEADER_BYTES);
    d0_wr64(h + D0_GPT_OFF_SIGNATURE, D0_GPT_SIGNATURE);
    d0_wr32(h + D0_GPT_OFF_REVISION, D0_GPT_REVISION);
    d0_wr32(h + D0_GPT_OFF_HEADER_SIZE, D0_GPT_HEADER_BYTES);
    d0_wr32(h + D0_GPT_OFF_HEADER_CRC, 0u);       /* 先置 0，最后回填 */
    d0_wr32(h + D0_GPT_OFF_RESERVED, 0u);
    d0_wr64(h + D0_GPT_OFF_MY_LBA, my_lba);
    d0_wr64(h + D0_GPT_OFF_ALT_LBA, alt_lba);
    d0_wr64(h + D0_GPT_OFF_FIRST_USABLE, first_usable);
    d0_wr64(h + D0_GPT_OFF_LAST_USABLE, last_usable);
    /* 磁盘 GUID 也是 EFI_GUID：必须走唯一的端序转换点 */
    d0_guid_display_to_disk(geom->disk_guid, disk_guid);
    d0_copy(h + D0_GPT_OFF_DISK_GUID, disk_guid, D0_GUID_BYTES);
    d0_wr64(h + D0_GPT_OFF_ENTRY_LBA, entry_lba);
    d0_wr32(h + D0_GPT_OFF_ENTRY_COUNT, entry_count);
    d0_wr32(h + D0_GPT_OFF_ENTRY_SIZE, D0_GPT_ENTRY_BYTES);
    d0_wr32(h + D0_GPT_OFF_ENTRY_ARRAY_CRC, array_crc);
    d0_wr32(h + D0_GPT_OFF_HEADER_CRC, d0_gpt_crc32(h, D0_GPT_HEADER_BYTES));
}

/* 主/备一致性（`AC-D0.10`）：任何不一致 ⇒ 明确报错，**不静默选边**。 */
static stfs_status_t d0_gpt_consistency(const uint8_t *ph, const uint8_t *bh,
                                        const uint8_t *pe, const uint8_t *be, size_t need)
{
    uint64_t array_sectors = (uint64_t)(need / (size_t)STFS_ST_SECTOR_BYTES);
    size_t i;

    /* 地址类：MyLBA / AlternateLBA 必须互换 */
    if (d0_rd64(ph + D0_GPT_OFF_MY_LBA) != d0_rd64(bh + D0_GPT_OFF_ALT_LBA)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    if (d0_rd64(ph + D0_GPT_OFF_ALT_LBA) != d0_rd64(bh + D0_GPT_OFF_MY_LBA)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    /* 内容类：必须逐字段相等 */
    if (d0_rd32(ph + D0_GPT_OFF_REVISION) != d0_rd32(bh + D0_GPT_OFF_REVISION)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    if (d0_rd32(ph + D0_GPT_OFF_HEADER_SIZE) != d0_rd32(bh + D0_GPT_OFF_HEADER_SIZE)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    if (d0_rd32(ph + D0_GPT_OFF_ENTRY_COUNT) != d0_rd32(bh + D0_GPT_OFF_ENTRY_COUNT)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    if (d0_rd32(ph + D0_GPT_OFF_ENTRY_SIZE) != d0_rd32(bh + D0_GPT_OFF_ENTRY_SIZE)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    if (d0_rd64(ph + D0_GPT_OFF_FIRST_USABLE) != d0_rd64(bh + D0_GPT_OFF_FIRST_USABLE)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    if (d0_rd64(ph + D0_GPT_OFF_LAST_USABLE) != d0_rd64(bh + D0_GPT_OFF_LAST_USABLE)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    if (d0_guid_equal(ph + D0_GPT_OFF_DISK_GUID, bh + D0_GPT_OFF_DISK_GUID) == 0) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    /* 条目数组地址：**两个 PartitionEntryLBA 合法地不同**（主在盘首、备在表头之前），
     * 故判据是"各自与自己的位置自洽"，而不是"两者相等"。 */
    if (d0_rd64(ph + D0_GPT_OFF_ENTRY_LBA) < 2u) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    if ((d0_rd64(ph + D0_GPT_OFF_ENTRY_LBA) + array_sectors) >
        d0_rd64(ph + D0_GPT_OFF_FIRST_USABLE)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    if ((d0_rd64(bh + D0_GPT_OFF_ENTRY_LBA) + array_sectors) !=
        d0_rd64(bh + D0_GPT_OFF_MY_LBA)) {
        return D0_ERR_BACKUP_MISMATCH;
    }
    /* 条目数组内容：逐字节一致 */
    for (i = 0u; i < need; ++i) {
        if (pe[i] != be[i]) {
            return D0_ERR_BACKUP_MISMATCH;
        }
    }
    return STFS_OK;
}

stfs_status_t d0_gpt_generate(const d0_partition_t *parts, uint32_t count,
                              const d0_gpt_geom_t *geom, d0_gpt_table_t *out)
{
    d0_gpt_layout_t lay;
    stfs_status_t rc;
    uint32_t i, j;
    uint32_t array_crc;

    if (geom == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (count > 0u && parts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (count > D0_GPT_ENTRY_MIN) {
        return STFS_ERR_NO_SPACE;
    }
    /* 摆位的**唯一推导点**在 d0_geometry.c（本文件不重写布局公式）。
     * 块大小来自 `geom->block_bytes`（0 ⇒ STFS_ST_SECTOR_BYTES）：4Kn 上 MyLBA/AlternateLBA/条目数组
     * 位置与 first/last_usable 全部按**设备逻辑块**表达，绝不假定 512。 */
    rc = d0_geometry_gpt_layout_bs(geom->total_lbas, D0_GPT_ENTRY_MIN,
                                   geom->block_bytes, &lay);
    if (rc != STFS_OK) {
        return rc;
    }

    d0_zfill((uint8_t *)out, sizeof(*out));
    out->entry_count = D0_GPT_ENTRY_MIN;
    out->primary_entry_lba = lay.primary_entry_lba;
    out->backup_entry_lba = lay.backup_entry_lba;
    out->backup_header_lba = lay.backup_header_lba;
    out->disk_last_lba = geom->total_lbas - 1u;

    for (i = 0u; i < D0_GPT_ENTRY_MIN; ++i) {
        uint8_t *e = out->entries[i].bytes;
        const d0_partition_t *p;
        uint8_t type_disk[D0_GUID_BYTES];
        uint8_t unique_disk[D0_GUID_BYTES];

        if (i >= count) {
            continue;                     /* 未用条目：保持全 0 */
        }
        p = &parts[i];
        if (p->count == 0u) {
            return STFS_ERR_INVALID_ARG;
        }
        if (p->start_lba > (UINT64_MAX - p->count)) {
            return STFS_ERR_INVALID_ARG;  /* 区间回绕防护 */
        }
        d0_guid_display_to_disk(p->type_guid, type_disk);
        d0_guid_display_to_disk(p->unique_guid, unique_disk);
        d0_copy(e + D0_GPT_ENTRY_OFF_TYPE_GUID, type_disk, D0_GUID_BYTES);
        d0_copy(e + D0_GPT_ENTRY_OFF_UNIQUE_GUID, unique_disk, D0_GUID_BYTES);
        d0_wr64(e + D0_GPT_ENTRY_OFF_FIRST_LBA, p->start_lba);
        d0_wr64(e + D0_GPT_ENTRY_OFF_LAST_LBA, p->start_lba + p->count - 1u);
        d0_wr64(e + D0_GPT_ENTRY_OFF_ATTRS, p->attrs);
        for (j = 0u; j < D0_GPT_NAME_CHARS; ++j) {
            d0_wr16(e + D0_GPT_ENTRY_OFF_NAME + (size_t)j * 2u, p->name[j]);
        }
        /* 备份条目数组 = 主条目数组（互为镜像，AC-D0.8） */
        d0_copy(out->backup_entries[i].bytes, e, D0_GPT_ENTRY_BYTES);
    }

    array_crc = d0_gpt_crc32(out->entries[0].bytes,
                             (size_t)D0_GPT_ENTRY_ARRAY_MIN_BYTES);
    d0_gpt_write_header(out->primary.bytes, geom, lay.primary_header_lba,
                        lay.backup_header_lba, lay.primary_entry_lba,
                        lay.usable.first_usable_lba, lay.usable.last_usable_lba,
                        D0_GPT_ENTRY_MIN, array_crc);
    d0_gpt_write_header(out->backup.bytes, geom, lay.backup_header_lba,
                        lay.primary_header_lba, lay.backup_entry_lba,
                        lay.usable.first_usable_lba, lay.usable.last_usable_lba,
                        D0_GPT_ENTRY_MIN, array_crc);
    return STFS_OK;
}

stfs_status_t d0_gpt_parse(const uint8_t *primary_header, size_t ph_len,
                           const uint8_t *primary_entries, size_t pe_len,
                           const uint8_t *backup_header, size_t bh_len,
                           const uint8_t *backup_entries, size_t be_len,
                           d0_gpt_table_t *out)
{
    stfs_status_t rc;
    uint32_t epc;
    size_t need, i;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = d0_gpt_verify_header(primary_header, ph_len);
    if (rc != STFS_OK) {
        return rc;
    }
    if (backup_header == NULL || bh_len == 0u) {
        return STFS_ERR_NOT_FOUND;        /* 备份表缺失：明确报错，不静默用主表 */
    }
    rc = d0_gpt_verify_header(backup_header, bh_len);
    if (rc != STFS_OK) {
        return rc;
    }
    epc = d0_rd32(primary_header + D0_GPT_OFF_ENTRY_COUNT);
    need = (size_t)epc * (size_t)D0_GPT_ENTRY_BYTES;
    if (primary_entries == NULL || pe_len < need) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (backup_entries == NULL || be_len < need) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (d0_gpt_crc32(primary_entries, need) !=
        d0_rd32(primary_header + D0_GPT_OFF_ENTRY_ARRAY_CRC)) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    if (d0_gpt_crc32(backup_entries, need) !=
        d0_rd32(backup_header + D0_GPT_OFF_ENTRY_ARRAY_CRC)) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    rc = d0_gpt_consistency(primary_header, backup_header, primary_entries,
                            backup_entries, need);
    if (rc != STFS_OK) {
        return rc;
    }

    d0_zfill((uint8_t *)out, sizeof(*out));
    d0_copy(out->primary.bytes, primary_header, D0_GPT_HEADER_BYTES);
    d0_copy(out->backup.bytes, backup_header, D0_GPT_HEADER_BYTES);
    out->entry_count = epc;
    out->primary_entry_lba = d0_rd64(primary_header + D0_GPT_OFF_ENTRY_LBA);
    out->backup_entry_lba = d0_rd64(backup_header + D0_GPT_OFF_ENTRY_LBA);
    out->backup_header_lba = d0_rd64(backup_header + D0_GPT_OFF_MY_LBA);
    out->disk_last_lba = d0_rd64(primary_header + D0_GPT_OFF_ALT_LBA);
    for (i = 0u; i < (size_t)epc; ++i) {
        d0_copy(out->entries[i].bytes, primary_entries + i * (size_t)D0_GPT_ENTRY_BYTES,
                D0_GPT_ENTRY_BYTES);
        d0_copy(out->backup_entries[i].bytes, backup_entries + i * (size_t)D0_GPT_ENTRY_BYTES,
                D0_GPT_ENTRY_BYTES);
    }
    return STFS_OK;
}

stfs_status_t d0_gpt_get_partitions(const d0_gpt_table_t *t, d0_partition_t *out,
                                    uint32_t cap, uint32_t *out_count)
{
    uint32_t i, j;
    uint32_t n = 0u;

    if (t == NULL || out == NULL || out_count == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (t->entry_count == 0u || t->entry_count > D0_MAX_PARTITIONS) {
        return STFS_ERR_INVALID_ARG;
    }
    if (t->entry_count > cap) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    for (i = 0u; i < t->entry_count; ++i) {
        const uint8_t *e = t->entries[i].bytes;
        d0_partition_t *p = &out[n];
        uint8_t type_disk[D0_GUID_BYTES];
        uint8_t unique_disk[D0_GUID_BYTES];
        uint64_t last;
        int empty = 1;

        /* 空槽判定：类型 GUID 全 0（UEFI 规范：未使用条目） */
        for (j = 0u; j < D0_GUID_BYTES; ++j) {
            if (e[j] != 0u) {
                empty = 0;
            }
        }
        if (empty != 0) {
            continue;
        }
        d0_zfill((uint8_t *)p, sizeof(*p));
        d0_copy(type_disk, e + D0_GPT_ENTRY_OFF_TYPE_GUID, D0_GUID_BYTES);
        d0_copy(unique_disk, e + D0_GPT_ENTRY_OFF_UNIQUE_GUID, D0_GUID_BYTES);
        d0_guid_disk_to_display(type_disk, p->type_guid);
        d0_guid_disk_to_display(unique_disk, p->unique_guid);
        p->start_lba = d0_rd64(e + D0_GPT_ENTRY_OFF_FIRST_LBA);
        last = d0_rd64(e + D0_GPT_ENTRY_OFF_LAST_LBA);
        if (last < p->start_lba) {
            return STFS_ERR_CORRUPT;      /* 末 < 始：盘上状态可疑，不猜 */
        }
        p->count = last - p->start_lba + 1u;
        p->attrs = d0_rd64(e + D0_GPT_ENTRY_OFF_ATTRS);
        for (j = 0u; j < D0_GPT_NAME_CHARS; ++j) {
            p->name[j] = d0_rd16(e + D0_GPT_ENTRY_OFF_NAME + (size_t)j * 2u);
        }
        p->present = 1u;
        n += 1u;
    }
    *out_count = n;
    return STFS_OK;
}

stfs_status_t d0_gpt_verify_mirror(const d0_gpt_table_t *t)
{
    size_t need;

    if (t == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (t->entry_count == 0u || t->entry_count > D0_MAX_PARTITIONS) {
        return STFS_ERR_INVALID_ARG;
    }
    need = (size_t)t->entry_count * (size_t)D0_GPT_ENTRY_BYTES;
    return d0_gpt_consistency(t->primary.bytes, t->backup.bytes,
                              t->entries[0].bytes, t->backup_entries[0].bytes, need);
}

/* ------------------------------------------------------------------ 盘级判定 */

stfs_status_t d0_disk_classify(const uint8_t *lba0, size_t lba0_len,
                               const uint8_t *lba1, size_t lba1_len,
                               d0_table_kind_t *kind)
{
    d0_mbr_table_t mbr;
    stfs_status_t rc;

    if (kind == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *kind = D0_TABLE_NONE;

    /* ① GPT 优先：LBA1 出现合法 "EFI PART" ⇒ 按 GPT 解析（AC-D0.13）。
     *    此时 LBA0 的保护性 MBR（0xEE）**不被**当作"用户分区"上报。 */
    if (d0_gpt_signature_ok(lba1, lba1_len) != 0) {
        *kind = D0_TABLE_GPT;
        return STFS_OK;
    }

    /* ② 否则按 MBR 判定 */
    if (lba0 == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (lba0_len < D0_MBR_SECTOR_BYTES) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (d0_mbr_signature_ok(lba0, lba0_len) == 0) {
        return STFS_ERR_CORRUPT;          /* 两种表都不成立 */
    }
    rc = d0_mbr_parse(lba0, lba0_len, &mbr);
    if (rc != STFS_OK) {
        return rc;
    }
    /* "保护性 MBR 却没有 GPT 签名" ⇒ 畸形盘：明确报错，
     * **不得**退化成把 0xEE 当普通分区上报（AC-D0.13 负对照）。 */
    if (d0_mbr_is_protective(&mbr) != 0) {
        return STFS_ERR_CORRUPT;
    }
    *kind = D0_TABLE_MBR;
    return STFS_OK;
}
