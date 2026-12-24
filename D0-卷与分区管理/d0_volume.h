/*
 * d0_volume.h — 卷管理动作的**边界判定**：创建 / 移除 / 空间调整
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`（包开发包 §1.2；`AC-D0.20` `.21` `.22` `.23`）。
 *
 * 本模块只做**判定与描述集合的维护**：不打开设备、不做 IO、零动态分配。
 * 分区表字节的生成由 `d0_part_table.c` 负责（本模块不碰字节）。
 *
 * 三条刻意保留的"不越权"边界：
 *   ① 区间一律**半开** `[start, start+count)`：相邻分区（前者末尾 == 后者起始）
 *      **不算重叠**（`AC-D0.20` 的负对照专打这里——最容易把半开写成闭区间）。
 *   ② 移除**不自动合并**相邻空洞、**不扩邻**：只把该分区移出集合，并把"被释放
 *      的区间"作为空洞如实**报告**（合并属"空间调整"的职责，`AC-D0.21`）。
 *   ③ 缩分区的"已用空间"**由调用方传入**：本包**不得**自行读文件系统元数据
 *      （不 include `meta.h` / `journal.h`，`AC-D0.23`）。
 *
 * 错误码一律**复用** `stfs.h` 已有值，本包不新增错误码（包开发包 §2.1 / §8.4）：
 *   重叠            → `STFS_ERR_ALREADY_EXISTS`
 *   越界/对齐/回绕   → `STFS_ERR_INVALID_ARG` / `STFS_ERR_ALIGN_INVALID`
 *   移除不存在的分区 → `STFS_ERR_NOT_FOUND`
 *   集合已满        → `STFS_ERR_NO_SPACE`
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_D0_VOLUME_H
#define STFS_D0_VOLUME_H

#include "stfs.h"
#include "d0_part_table.h"
#include "d0_geometry.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 一个盘上的分区描述集合（调用方提供存储；容量 = GPT 条目上限）。 */
typedef struct d0_part_set {
    d0_partition_t parts[D0_MAX_PARTITIONS];
    uint32_t count;
} STFS_ALIGN8 d0_part_set_t;

/* 一段空闲区间（半开 [start_lba, start_lba + count)）。 */
typedef struct d0_gap {
    uint64_t start_lba;
    uint64_t count;
} STFS_ALIGN8 d0_gap_t;

#define D0_MAX_GAPS (D0_MAX_PARTITIONS + 1u)

/* 空洞报告：位置 + 总数。**只报告，不落盘**（空洞不存储在分区表里）。 */
typedef struct d0_gap_report {
    d0_gap_t gaps[D0_MAX_GAPS];
    uint32_t count;
    uint64_t total_free;
} STFS_ALIGN8 d0_gap_report_t;

/** 置空集合（显式清零循环，不依赖宿主函数）。 */
stfs_status_t d0_volume_init(d0_part_set_t *set);

/**
 * 创建：判定"对齐 + 越界 + 与既有分区重叠"。
 *
 *   · 半开区间有交集 ⇒ `STFS_ERR_ALREADY_EXISTS`（**相邻不算**）；
 *   · 对齐/越界 ⇒ `STFS_ERR_ALIGN_INVALID` / `STFS_ERR_INVALID_ARG`；
 *   · 成功则把 `*req` 追加进集合（`present = 1`）。
 */
stfs_status_t d0_volume_create(d0_part_set_t *set, const d0_partition_t *req,
                               const d0_geometry_t *g, const d0_usable_t *usable);

/**
 * 移除：不存在 ⇒ `STFS_ERR_NOT_FOUND`。
 * 只把该槽移出集合，**不合并空洞、不改动其余分区**；
 * `out_gap`（可传 `NULL`）回填被释放的区间。
 */
stfs_status_t d0_volume_remove(d0_part_set_t *set, uint32_t index, d0_gap_t *out_gap);

/**
 * 空间调整（扩/缩：起始 LBA 不变，只改末尾）。
 *
 *   · 缩：`new_count < used_lbas` ⇒ `STFS_ERR_INVALID_ARG`
 *     （"缩需先满足文件系统侧条件"，`§16.2`；已用空间由调用方给出）；
 *   · 扩：新末尾 > 上限，或与其它分区重叠 ⇒ 报错；**恰好等于上限必须成功**；
 *   · 成功则把 `parts[index].count` 更新为 `new_count`。
 */
stfs_status_t d0_volume_resize(d0_part_set_t *set, uint32_t index, uint64_t new_count,
                               uint64_t used_lbas, const d0_usable_t *usable);

/**
 * 空洞报告（`AC-D0.21`）：列出可用区内的空闲区间（相邻空闲**只在报告里**合并）
 * 与空闲总量。分区集合本身不变。
 */
stfs_status_t d0_volume_gaps(const d0_part_set_t *set, const d0_usable_t *usable,
                             d0_gap_report_t *out);

#ifdef __cplusplus
}
#endif

#endif /* STFS_D0_VOLUME_H */
