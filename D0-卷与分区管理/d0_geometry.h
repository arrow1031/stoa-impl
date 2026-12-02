/*
 * d0_geometry.h — 对齐判定 + **块大小记录**（归属：开发包 `D0-卷与分区管理`）
 * ============================================================================
 * 契约出处：`10-公共约定.md` §16.1（块大小契约）、`stoa-impl/D0-卷与分区管理/开发包.md`
 *           §1.2 / §1.3 / §4.4、`AC-D0.14` / `.15` / `.17` / `.18` / `.19`。
 *
 * 本模块**只做两件事**：
 *   ① **记录与报告**设备自述的块大小（`block_size`）——**不做**任何
 *      "设备块 ↔ 512 B 扇区"的换算；那笔换算的唯一所有者是**包 20**
 *      （`safepath_platform_*` 的 `sectors_per_block` 分支，`§16.1`）。
 *   ② 对齐与越界**判定**：分区起始偏移与设备块大小、簇大小的一致性；
 *      分区末尾是否越过可用上限。判定失败一律**明确报错**，
 *      **不自动向上取整**（自动取整会让包 20 读到错误位置而全链路无报错）。
 *
 * 单位：
 *   · LBA 一律以 **FS 扇区**为单位，其字节数取自单一事实源
 *     `STFS_ST_SECTOR_BYTES`（所有者：包 30 的 `stfs_storage_layout.h`）；
 *     本模块内**不得**出现字面量 `512` 参与块大小相关运算（`AC-D0.19`）。
 *   · `block_size` / `cluster_size` 都是**字节**，`uint32`。
 *   · 设备块大小**不必**等于 FS 扇区字节数：512 与 4096 都必须能过（`AC-D0.18`）。
 *
 * 无状态：本模块**没有任何全局/静态状态**——块大小只存放在调用方给出的
 * `d0_geometry_t` 里，故同一次运行可交错处理 512 与 2048 两种设备（`AC-D0.18`）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_D0_GEOMETRY_H
#define STFS_D0_GEOMETRY_H

#include "stfs.h"
#include "d0_part_table.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 一个设备的**实测**几何（块大小来自设备自述，由调用方传入）。 */
typedef struct d0_geometry {
    uint32_t block_size;    /* 设备自述块大小（字节）：只记录、只报告，**不换算** */
    uint32_t cluster_size;  /* 簇大小（字节），由调用方给出（4096 / 16384 / 65536） */
    uint64_t total_lbas;    /* 盘的总扇区数（FS 扇区单位，见 STFS_ST_SECTOR_BYTES） */
} STFS_ALIGN8 d0_geometry_t;

/* 结构性可用区间（含两端）。分区表不同，推导值不同，故由本模块单点给出。 */
typedef struct d0_usable {
    uint64_t first_usable_lba;   /* 含 */
    uint64_t last_usable_lba;    /* 含：末尾 LBA 必须 ≤ 本值（AC-D0.15） */
} STFS_ALIGN8 d0_usable_t;

/*
 * GPT 的固定摆位（**唯一推导点**：分区表生成与对齐判定都从这里取）。
 *
 *   LBA 0            保护性 MBR（UEFI 规范固定，不是 StFS 类型标识）
 *   LBA 1            主表头（92 B）
 *   LBA 2 …          主条目数组（entry_count × 128 B，最小 16 KiB）
 *   …                （可用区）
 *   末-1-array …     备份条目数组
 *   末 LBA           备份表头（92 B）
 */
typedef struct d0_gpt_layout {
    uint64_t primary_header_lba;
    uint64_t primary_entry_lba;
    uint64_t backup_entry_lba;
    uint64_t backup_header_lba;
    d0_usable_t usable;
} STFS_ALIGN8 d0_gpt_layout_t;

/**
 * 初始化几何。**块大小按实测**：0 或非 2 的幂一律 `STFS_ERR_INVALID_ARG`，
 * 绝不"默认 512"（`AC-D0.17`）；簇大小同理。
 */
stfs_status_t d0_geometry_init(d0_geometry_t *g, uint32_t block_size,
                               uint32_t cluster_size, uint64_t total_lbas);

/** LBA → 字节（`lba × STFS_ST_SECTOR_BYTES`）；溢出返回 `STFS_ERR_INVALID_ARG`。 */
stfs_status_t d0_geometry_lba_to_bytes(uint64_t lba, uint64_t *out_bytes);

/**
 * 起始偏移对齐判定（`AC-D0.14`）：起始 LBA 换算成字节后必须**同时**是
 * ① 设备块大小的整数倍、② 簇大小的整数倍。不满足 ⇒ `STFS_ERR_ALIGN_INVALID`。
 */
stfs_status_t d0_geometry_check_start(const d0_geometry_t *g, uint64_t start_lba);

/** 末尾 LBA 判定（`AC-D0.15`）：必须落在 `[first_usable, last_usable]` 内。 */
stfs_status_t d0_geometry_check_end(const d0_usable_t *usable, uint64_t last_lba);

/** 半开区间 `[start, start+count)` 的整体判定（对齐 + 末尾）。 */
stfs_status_t d0_geometry_check_extent(const d0_geometry_t *g, const d0_usable_t *usable,
                                       uint64_t start_lba, uint64_t count);

/** MBR 盘的可用区间：LBA0 是分区表本身，故可用区从 LBA 1 起。 */
stfs_status_t d0_geometry_usable_mbr(uint64_t total_lbas, d0_usable_t *out);

/**
 * GPT 的固定摆位推导（唯一实现点）。盘太小放不下"主表 + 备份表"时返回
 * `STFS_ERR_NO_SPACE`；`entry_count == 0` 视为最小条目数（`D0_GPT_ENTRY_MIN`）。
 */
stfs_status_t d0_geometry_gpt_layout(uint64_t total_lbas, uint32_t entry_count,
                                     d0_gpt_layout_t *out);

/**
 * **加性**（4Kn 修正）：把 GPT 摆位推导里的**设备块大小**变成显式入参。
 *
 * `total_lbas` 的单位**随 `block_bytes` 一起变**（设备逻辑块，而不是 FS 扇区）：
 * 4Kn 设备的 `LBA1` 在字节 4096，条目数组占 `entry_count*128/block_bytes` 个设备块
 * （128 条 ⇒ 4Kn 上 4 个块、FS 扇区上 32 个）。`block_bytes == 0` 视为
 * `STFS_ST_SECTOR_BYTES` ⇒ **512 路径逐字节不变**（既有调用方零改动）。
 * `d0_geometry_gpt_layout()` 就是本函数传 512 的一层薄壳 ⇒ 摆位仍**唯一推导点**。
 *
 * 明确拒（**绝不向上取整**——取整会让 `first_usable`/备份位置与盘上实写位置**不一致**）：
 *   · `block_bytes` 非 2 的幂或 < STFS_ST_SECTOR_BYTES ⇒ `STFS_ERR_INVALID_ARG`（与 `d0_geometry_init` 同源）；
 *   · `entry_count*128` 不是 `block_bytes` 的整数倍 ⇒ `STFS_ERR_NOT_SUPPORTED`；
 *   · 盘太小放不下"主表 + 备份表" ⇒ `STFS_ERR_NO_SPACE`。
 */
stfs_status_t d0_geometry_gpt_layout_bs(uint64_t total_lbas, uint32_t entry_count,
                                        uint32_t block_bytes, d0_gpt_layout_t *out);

#ifdef __cplusplus
}
#endif

#endif /* STFS_D0_GEOMETRY_H */
