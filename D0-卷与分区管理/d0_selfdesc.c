/*
 * d0_selfdesc.c — 分区自述（VBR + 精简超级块）的纯构造/校验实现
 * ============================================================================
 * 见 `d0_selfdesc.h` 的契约说明。本文件是**纯函数层**：无系统头（freestanding）、
 * 无 IO、无分配、无打印。CRC32C 只调包 20 的 `stfs_sp_crc32c()`（唯一实现点，
 * 本包不另写多项式——与 d0_format.c 委托包 40 落盘是同一纪律）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_selfdesc.h"
#include "safepath.h"   /* stfs_sp_crc32c()：CRC32C 唯一实现点（包 20） */

/* 扇区字节数的唯一事实源在包 30（STFS_ST_SECTOR_BYTES）；
 * 这里用编译期断言把"超级块在 LBA 2"与事实源钉死，而不是再定义一个常量。 */
STFS_STATIC_ASSERT(D0_SELFDESC_SUPER_LBA * STFS_ST_SECTOR_BYTES ==
                   D0_SELFDESC_SUPER_OFFSET_BYTES,
                   "精简超级块必须落在分区偏移 1024（LBA 2）");
STFS_STATIC_ASSERT(D0_SELFDESC_SUPER_LBA < STFS_LAYOUT_COMPAT_SECTORS,
                   "两个自述扇区必须落在兼容区内（不碰总账/引导表/事件区）");

/* freestanding：不出现 <string.h>，显式字节循环（与包内既有做法一致）。 */
static void d0_sd_zero(uint8_t *p, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++) {
        p[i] = 0u;
    }
}

static void d0_sd_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void d0_sd_put32(uint8_t *p, uint32_t v)
{
    uint32_t i;
    for (i = 0u; i < 4u; i++) {
        p[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
    }
}

static void d0_sd_put64(uint8_t *p, uint64_t v)
{
    uint32_t i;
    for (i = 0u; i < 8u; i++) {
        p[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
    }
}

static uint16_t d0_sd_get16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t d0_sd_get32(const uint8_t *p)
{
    uint32_t v = 0u;
    uint32_t i;
    for (i = 0u; i < 4u; i++) {
        v |= ((uint32_t)p[i]) << (8u * i);
    }
    return v;
}

static uint64_t d0_sd_get64(const uint8_t *p)
{
    uint64_t v = 0u;
    uint32_t i;
    for (i = 0u; i < 8u; i++) {
        v |= ((uint64_t)p[i]) << (8u * i);
    }
    return v;
}

stfs_status_t d0_selfdesc_build_vbr(uint8_t *out, uint64_t total_sectors,
                                    uint32_t cluster_size)
{
    static const uint8_t jump[3] = { 0xEBu, 0x52u, 0x90u };   /* NTFS 同构跳转 */
    static const char oem[] = D0_VBR_OEM_ID;   /* 头文件宏单一事实源（恰 8 字节 + NUL） */
    uint32_t spc;
    uint32_t i;

    if (out == 0 || total_sectors == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (cluster_size == 0u || (cluster_size % STFS_ST_SECTOR_BYTES) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    spc = cluster_size / STFS_ST_SECTOR_BYTES;
    if (spc == 0u || spc > 255u) {
        return STFS_ERR_INVALID_ARG;      /* 放不进 u8 ⇒ 如实拒绝，不截断 */
    }

    /* 规则 ③：先显式覆盖整扇区（清残留），再落字段。 */
    d0_sd_zero(out, (uint32_t)STFS_ST_SECTOR_BYTES);

    for (i = 0u; i < 3u; i++) {
        out[D0_VBR_OFF_JUMP + i] = jump[i];
    }
    /* 规则 ①：OEM ID = "STFS    "（8 字节，盘上全大写 4 字节名 + 4 空格，
     * 与 NTFS 的 OEM ID 同构）。字面量取自 D0_VBR_OEM_ID 单一事实源。 */
    for (i = 0u; i < 8u; i++) {
        out[D0_VBR_OFF_OEM_ID + i] = oem[i];
    }
    d0_sd_put16(out + D0_VBR_OFF_BPS, (uint16_t)STFS_ST_SECTOR_BYTES);
    out[D0_VBR_OFF_SPC] = (uint8_t)spc;
    d0_sd_put16(out + D0_VBR_OFF_RSVD, 0u);
    /* [0x10,0x15) / [0x16,0x18) 按 NTFS 惯例必须为 0 —— 已由整扇区清零保证。 */
    out[D0_VBR_OFF_MEDIA] = D0_VBR_MEDIA_FIXED;
    d0_sd_put16(out + D0_VBR_OFF_SPT, 63u);
    d0_sd_put16(out + D0_VBR_OFF_HEADS, 255u);
    /* hidden_sectors：VBR 是**分区相对**结构，本层不知道分区在盘上的起始 LBA，
     * 如实置 0（自报字段，不参与任何读路径判据）。 */
    d0_sd_put32(out + D0_VBR_OFF_HIDDEN, 0u);
    d0_sd_put64(out + D0_VBR_OFF_TOTAL_SECTORS, total_sectors);
    out[D0_VBR_OFF_SIGNATURE] = 0x55u;
    out[D0_VBR_OFF_SIGNATURE + 1u] = 0xAAu;
    return STFS_OK;
}

/* ★REV 2026-12-02（v2 头定稿）：构造按附二 v2 布局（struct_size = 128）整扇区写。
 * 布局常量全部取自包 20 stfs_disk_layout.h（单一事实源），本文件不留字面量；
 * 预埋字段一律 0（0 = 未使用/未知），故只把 magic/尺寸/版本/几何/两个 CRC 与非零的
 * feature_set_size 落盘，其余靠"整扇区先清零"保证。 */
stfs_status_t d0_selfdesc_build_super(uint8_t *out, const uint8_t *vbr,
                                      uint64_t total_sectors, uint32_t cluster_size)
{
    if (out == 0 || vbr == 0 || total_sectors == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 规则 ③：先整扇区清零 ⇒ 三组特性位、flags_reserved、volume_uuid、format_tool_ver、
     * reserved_ext 与 [128,512) 预埋大区**天然全 0**（不许留上一轮的残留）。 */
    d0_sd_zero(out, (uint32_t)STFS_ST_SECTOR_BYTES);
    d0_sd_put64(out + STFS_SUPER_OFF_MAGIC, STFS_LEDGER_MAGIC);
    d0_sd_put32(out + STFS_SUPER_OFF_STRUCT_SIZE, D0_SELFDESC_SUPER_STRUCT_SIZE);
    d0_sd_put32(out + STFS_SUPER_OFF_VERSION, STFS_DISK_FORMAT_VERSION);
    d0_sd_put32(out + STFS_SUPER_OFF_CLUSTER_SIZE, cluster_size);
    d0_sd_put64(out + STFS_SUPER_OFF_TOTAL_SECTORS, total_sectors);
    d0_sd_put32(out + STFS_SUPER_OFF_VBR_CRC32C,
                stfs_sp_crc32c(vbr, (size_t)STFS_ST_SECTOR_BYTES));
    d0_sd_put32(out + STFS_SUPER_OFF_FEATURE_SET_SIZE, STFS_SUPER_V2_FEATURE_SET_SIZE);
    /* 两个 CRC 各管一段、互不覆盖，都必须在字段写完之后算：
     *   tail 覆盖 [40, struct_size)＝特性区 + 全部预埋位（不含 [36,40) 自身）；
     *   head 覆盖 [0,32)（不含 [32,36) 自身，与 v1 同口径同位置）。 */
    d0_sd_put32(out + STFS_SUPER_OFF_TAIL_CRC32C,
                stfs_sp_crc32c(out + STFS_SUPER_V2_TAIL_CRC_FIRST,
                               (size_t)(D0_SELFDESC_SUPER_STRUCT_SIZE -
                                        STFS_SUPER_V2_TAIL_CRC_FIRST)));
    d0_sd_put32(out + STFS_SUPER_OFF_HEAD_CRC32C,
                stfs_sp_crc32c(out, (size_t)D0_SELFDESC_SUPER_HEAD_CRC_BYTES));
    return STFS_OK;
}

/* ★REV 2026-12-02（v2 头定稿）：校验按 v2 判据逐项判红，任何一项不符 ⇒ STFS_ERR_CORRUPT
 * （按未格式化处理；绝不"看着像就认"）。判据顺序：
 *   magic → struct_size → version → head CRC → feature_set_size → tail CRC
 *         → vbr_crc32c → [128,512) 禁零 → BPB 自洽。
 * 为什么要显式禁零 [128,512)：该区**不在 tail CRC 覆盖范围内**（tail 只到 struct_size），
 * 若不禁零，"预埋大区被改"就会无声通过 —— 而附二判据⑫要求改任意预埋字节都必须拒。 */
stfs_status_t d0_selfdesc_verify(const uint8_t *vbr, const uint8_t *super)
{
    static const char oem[] = D0_VBR_OEM_ID;   /* 头文件宏单一事实源（恰 8 字节 + NUL） */
    uint32_t i;
    uint32_t struct_size;

    if (vbr == 0 || super == 0) {
        return STFS_ERR_INVALID_ARG;
    }
    /* VBR 两锚点：55 AA + OEM ID（任一不符 ⇒ 不认）。 */
    if (vbr[D0_VBR_OFF_SIGNATURE] != 0x55u || vbr[D0_VBR_OFF_SIGNATURE + 1u] != 0xAAu) {
        return STFS_ERR_CORRUPT;
    }
    for (i = 0u; i < 8u; i++) {
        if (vbr[D0_VBR_OFF_OEM_ID + i] != oem[i]) {
            return STFS_ERR_CORRUPT;
        }
    }
    /* 超级块：先认身份（magic/尺寸/版本），再验两段 CRC。 */
    if (d0_sd_get64(super + STFS_SUPER_OFF_MAGIC) != STFS_LEDGER_MAGIC) {
        return STFS_ERR_CORRUPT;
    }
    struct_size = d0_sd_get32(super + STFS_SUPER_OFF_STRUCT_SIZE);
    if (struct_size != D0_SELFDESC_SUPER_STRUCT_SIZE) {
        /* v2 定长 128。将来若再改布局：按 version 分支、并按 min(struct_size, sizeof) 取长，
         * 现在如实拒 —— 不猜长度、不"看着够长就认"。 */
        return STFS_ERR_CORRUPT;
    }
    if (d0_sd_get32(super + STFS_SUPER_OFF_VERSION) != STFS_DISK_FORMAT_VERSION) {
        return STFS_ERR_CORRUPT;
    }
    if (stfs_sp_crc32c(super, (size_t)D0_SELFDESC_SUPER_HEAD_CRC_BYTES) !=
        d0_sd_get32(super + STFS_SUPER_OFF_HEAD_CRC32C)) {
        return STFS_ERR_CORRUPT;
    }
    if (d0_sd_get32(super + STFS_SUPER_OFF_FEATURE_SET_SIZE) !=
        STFS_SUPER_V2_FEATURE_SET_SIZE) {
        return STFS_ERR_CORRUPT;
    }
    if (stfs_sp_crc32c(super + STFS_SUPER_V2_TAIL_CRC_FIRST,
                       (size_t)(struct_size - STFS_SUPER_V2_TAIL_CRC_FIRST)) !=
        d0_sd_get32(super + STFS_SUPER_OFF_TAIL_CRC32C)) {
        return STFS_ERR_CORRUPT;
    }
    /* 首扇区联动：记录的 VBR CRC 必须与实际首扇区重算值一致（伪造魔数到此现形）。 */
    if (stfs_sp_crc32c(vbr, (size_t)STFS_ST_SECTOR_BYTES) !=
        d0_sd_get32(super + STFS_SUPER_OFF_VBR_CRC32C)) {
        return STFS_ERR_CORRUPT;
    }
    /* [128,512) 预埋大区：不在 tail CRC 覆盖内 ⇒ 必须在这里显式禁零。 */
    for (i = STFS_SUPER_OFF_RESERVED_BIG; i < (uint32_t)STFS_ST_SECTOR_BYTES; i++) {
        if (super[i] != 0u) {
            return STFS_ERR_CORRUPT;
        }
    }
    /* BPB 自洽：扇区大小必须是 512（STFS_ST_SECTOR_BYTES，唯一事实源）。 */
    if (d0_sd_get16(vbr + D0_VBR_OFF_BPS) != (uint16_t)STFS_ST_SECTOR_BYTES) {
        return STFS_ERR_CORRUPT;
    }
    return STFS_OK;
}
