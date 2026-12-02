/*
 * d0_selfdesc.h — 分区自述（首扇区 VBR + 偏移 1024 精简超级块）的**纯构造/校验**
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`（格式化路径的一部分；加性新增，不改既有文件语义）。
 *
 * 背景（设计裁定 + 两侧惯例，不许自创）：
 *   旧缺陷——`d0_mkfs --whole-disk` 不写分区首扇区 ⇒ 旧文件系统引导扇区残留，
 *   工具误报（实测 DiskGenius 把 StFS 分区报成 `NTFS(隐藏)`）。
 *
 * 五条规则（逐条有出处）：
 *   ① 首扇区＝VBR，与 NTFS 逐字段同构：
 *      `0x00` 跳转 3 字节 `EB 52 90`；`0x03` 8 字节 OEM ID `STFS    `（盘上全大写，= 4 字节名 + 4 空格）；
 *      `0x0B` 起 BPB 样字段（扇区大小 512、簇大小、总扇区数）；`0x1FE` = `55 AA`。
 *   ② 分区偏移 1024（0x400，= LBA 2）放精简超级块 v2（struct_size = 128，布局见下）：
 *      `STFS_LEDGER_MAGIC`（stfs.h 单一事实源，禁止新造魔数）+ 格式版本
 *      `STFS_DISK_FORMAT_VERSION`（包 20 单一事实源）+ 首扇区 CRC32C
 *      （`stfs_sp_crc32c()` 唯一实现点）+ head/tail 两段 CRC（各管一段）。
 *      出处：ext4 超级块固定在分区偏移 1024。
 *   ③ 写首扇区前**显式覆盖整扇区**（构造一律从全零扇区起步，清残留，不是只改几个字节）。
 *   ④ 快速格式化只写元数据区（首扇区 + 超级块 + 既有布局区），不全盘清零——
 *      本模块只产出两个扇区的字节，落盘归调用方。
 *   ⑤ 脏盘免疫：`d0_selfdesc_verify()` 只信 magic + `struct_size` + 版本 + head/tail 两个
 *      CRC（v2，附二）全对、且 `[128,512)` 预埋大区全 0 的结构，不合规一律报
 *      `STFS_ERR_CORRUPT`（= 按未格式化处理），绝不"看着像就认"。
 *
 * 本模块是**纯函数层**：不做 IO、不打开设备、不分配内存、不打印、不含系统头
 * （freestanding 可编）。盘上落盘有**两个**调用点（都只做"把这两个扇区写下去"）：
 *   ① `tools/d0_mkfs.c`（工具面格式化）；
 *   ② `d0_format.c` 的 `d0_vf_write_selfdesc()`（**API 面**格式化，2026-11-11 补）。
 *      为什么必须有 ②：`AC-A0.8` 要求"经驱动做原生管理（…格式化）"，驱动走 API；
 *      只有 ① 时，经 API 格式化的卷首扇区仍是脏的、没有自述 ⇒ 工具会把 StFS 分区
 *      误报成旧文件系统（`verify/T18-缺口上报.md:96-117` 的实测）。
 *
 * 两个目标扇区都落在包 20 布局的**兼容区**内（[0, STFS_LAYOUT_COMPAT_SECTORS)，
 * 该区"仅传统 BIOS 引导与引导配置，安全路径不读它"）⇒ 与总账/引导表/事件区零冲突。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_D0_SELFDESC_H
#define STFS_D0_SELFDESC_H

#include "stfs.h"
#include "stfs_disk_layout.h"   /* STFS_DISK_FORMAT_VERSION / STFS_LEDGER_MAGIC（单一事实源） */
#include "stfs_storage_layout.h" /* STFS_ST_SECTOR_BYTES（包 30 单一事实源） */

#ifdef __cplusplus
extern "C" {
#endif

/* VBR 字段偏移（与 NTFS 同构；偏移本身是 NTFS 惯例，不是 StFS 发明）。 */
#define D0_VBR_OFF_JUMP          0x00u   /* 3 字节：EB 52 90 */
#define D0_VBR_OFF_OEM_ID        0x03u   /* 8 字节："STFS    "（盘上全大写 4 字节名 + 4 空格） */
#define D0_VBR_OFF_BPS           0x0Bu   /* u16：每扇区字节数 = STFS_ST_SECTOR_BYTES */
#define D0_VBR_OFF_SPC           0x0Du   /* u8 ：每簇扇区数 */
#define D0_VBR_OFF_RSVD          0x0Eu   /* u16：保留扇区数 = 0 */
#define D0_VBR_OFF_MEDIA         0x15u   /* u8 ：介质描述符 = 0xF8（固定盘惯例） */
#define D0_VBR_OFF_SPT           0x18u   /* u16：每道扇区数 = 63（CHS 兼容惯例） */
#define D0_VBR_OFF_HEADS         0x1Au   /* u16：磁头数 = 255（CHS 兼容惯例） */
#define D0_VBR_OFF_HIDDEN        0x1Cu   /* u32：隐藏扇区数 = 0（分区相对视角，见实现注释） */
#define D0_VBR_OFF_TOTAL_SECTORS 0x28u   /* u64：总扇区数 */
#define D0_VBR_OFF_SIGNATURE     0x1FEu  /* 2 字节：55 AA */

#define D0_VBR_OEM_ID            "STFS    "   /* 恰 8 字节 */
#define D0_VBR_MEDIA_FIXED       0xF8u

/* 精简超级块：分区偏移 1024 字节（= LBA 2），独占一个 512 B 扇区。 */
#define D0_SELFDESC_SUPER_OFFSET_BYTES 1024u
#define D0_SELFDESC_SUPER_LBA \
    (D0_SELFDESC_SUPER_OFFSET_BYTES / 512u)   /* = 2；512 = STFS_ST_SECTOR_BYTES 字面展开，
                                               * 避免宏依赖顺序；编译期由静态断言钉死 */

/*
 * 精简超级块 v2 头布局（小端，位于该扇区起始；**附二定稿**
 * STFS-COORD/52-盘上版本管理-三档特性位-2026-12-02.md 附二.1，struct_size = 128）：
 *   [  0,  8)  magic            = STFS_LEDGER_MAGIC（stfs.h 单一事实源）
 *   [  8, 12)  struct_size      = 128（唯一定长权威；v1 = 36）
 *   [ 12, 16)  version          = STFS_DISK_FORMAT_VERSION（= 2，包 20 单一事实源）
 *   [ 16, 20)  cluster_size
 *   [ 20, 28)  total_sectors    u64
 *   [ 28, 32)  vbr_crc32c       = 首扇区整 512 B 的 CRC32C（包 20 stfs_sp_crc32c()）
 *   [ 32, 36)  head_crc32c      = [0, 32) 的 CRC32C（头部自完整性，与 v1 同口径）
 *   [ 36, 40)  tail_crc32c      = [40, struct_size) 的 CRC32C（一把管住所有扩展/预埋字段）
 *   [ 40, 44)  feature_set_size = 32
 *   [ 44, 52)  compat_bits / [52, 60) ro_compat_bits / [60, 68) incompat_bits（各 u64）
 *   [ 68,128)  flags_reserved / volume_uuid / format_tool_ver / reserved_ext（当前全 0）
 *   [128,512)  reserved_big（**必须全 0**；不在 tail CRC 覆盖内，由 verify 显式禁零）
 *
 * 常量一律取包 20 stfs_disk_layout.h（唯一事实源）；本头不再写数值字面量。
 */
#define D0_SELFDESC_SUPER_STRUCT_SIZE    STFS_SUPER_V2_STRUCT_SIZE
#define D0_SELFDESC_SUPER_HEAD_CRC_BYTES STFS_SUPER_V2_HEAD_CRC_BYTES
#define D0_SELFDESC_SUPER_TAIL_CRC_FIRST STFS_SUPER_V2_TAIL_CRC_FIRST

/**
 * 构造首扇区 VBR（规则 ①③）：out 先整扇区清零再落字段 ⇒ 旧引导扇区一字节不留。
 * cluster_size 必须是 512 的非零倍数且商 <= 255（4096/16384/65536 都满足），否则
 * STFS_ERR_INVALID_ARG（不静默截断）。
 */
stfs_status_t d0_selfdesc_build_vbr(uint8_t *out, uint64_t total_sectors,
                                    uint32_t cluster_size);

/** 构造精简超级块扇区（规则 ②③）：整扇区清零后落头；vbr 为刚构造的首扇区（算 CRC 用）。 */
stfs_status_t d0_selfdesc_build_super(uint8_t *out, const uint8_t *vbr,
                                      uint64_t total_sectors, uint32_t cluster_size);

/**
 * 脏盘免疫校验（规则 ⑤，v2）：以下**全部**成立才返回 STFS_OK ——
 *   VBR：55 AA + OEM ID "STFS    "；
 *   超级块：magic == STFS_LEDGER_MAGIC、`struct_size == 128`、
 *           `version == STFS_DISK_FORMAT_VERSION`、head_crc32c 对 [0,32)、
 *           `tail_crc32c` 对 [40,128)、`feature_set_size == 32`、
 *           `vbr_crc32c` 与实际 VBR 重算值对、`[128,512)` 预埋大区全 0。
 * 任何一项不合规 ⇒ STFS_ERR_CORRUPT（按未格式化处理；伪造魔数/残留垃圾一律不认）。
 */
stfs_status_t d0_selfdesc_verify(const uint8_t *vbr, const uint8_t *super);

#ifdef __cplusplus
}
#endif

#endif /* STFS_D0_SELFDESC_H */
