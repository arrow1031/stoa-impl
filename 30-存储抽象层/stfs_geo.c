/*
 * stfs_geo.c — 几何与单位算术的唯一实现（纯函数；无 IO、无 libc、不依赖包 40）
 * ============================================================================
 *
 * 契约与理由见 `stfs_geo.h`。本文件只回答一件事：**这些算术到底怎么算**。
 *
 * 逐条对应（每条都是 2026-12-15/16 现场的一个副本）：
 *   · `stfs_geo_sectors_per_cluster`     ← 驱动 `spc = cluster_size / STFS_FS_SECTOR`
 *   · `stfs_geo_clusters_from_segments`  ← 驱动 `clusters += segments[i].sectors / spc`（14 行）
 *   · `stfs_geo_clusters_of_bytes`       ← 各处 `(bytes + 载荷 - 1) / 载荷`（ceil/floor 分歧）
 *   · `stfs_geo_cluster_span`            ← 「偏移 + 长度 ⇒ 簇范围」的手写版本
 *   · `stfs_geo_sectors_of_bytes`        ← 驱动 `off_bytes % 512 ⇒ 拒` / `off / 512` 的口径
 *   · `stfs_geo_max_clusters`            ← 驱动 `STFS_WIN_ALLOC_MAX_CLUSTERS`（策略上界）
 *   · `stfs_geo_cluster_width_bytes`     ← 驱动那条钉宽度的静态断言（移到这里，宽度是库的事实）
 *
 * 实现纪律：
 *   ① 只做整数运算（10-公共约定 §2：禁浮点）；
 *   ② **失败不写出参**（调用方拿不到「看起来像结果」的 0）；
 *   ③ 每个除法前先证明除数非 0（簇档位合法 ⇒ 载荷 ≥ 4088、spc ≥ 8 ⇒ 不会除零）；
 *   ④ 所有加法在可能溢出前先与上界比较（不靠 wchar 回绕来「兜住」）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_geo.h"

/* ------------------------------------------------------------------ */
/* 事实 A：单位与簇档位                                              */
/* ------------------------------------------------------------------ */

uint32_t stfs_geo_sector_bytes(void)
{
    return (uint32_t)STFS_ST_SECTOR_BYTES;
}

uint32_t stfs_geo_cluster_head_bytes(void)
{
    return (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
}

uint32_t stfs_geo_default_cluster_size(void)
{
    return (uint32_t)STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
}

uint32_t stfs_geo_min_cluster_size(void)
{
    return (uint32_t)STFS_STORAGE_MIN_CLUSTER_SIZE;
}

uint32_t stfs_geo_max_cluster_size(void)
{
    return (uint32_t)STFS_STORAGE_MAX_CLUSTER_SIZE;
}

uint32_t stfs_geo_max_segments(void)
{
    return (uint32_t)STFS_STORAGE_MAX_SEGMENTS;
}

uint32_t stfs_geo_cluster_size_valid(uint32_t cluster_size)
{
    /* 唯一判据在契约（`STFS_CLUSTER_SIZE_VALID`，30 的 `STFS_STORAGE_CLUSTER_SIZE_VALID`
     * 是它的别名）：本层不另写一份三档清单。 */
    return STFS_CLUSTER_SIZE_VALID(cluster_size) ? 1u : 0u;
}

uint32_t stfs_geo_sectors_per_cluster(uint32_t cluster_size)
{
    if (!stfs_geo_cluster_size_valid(cluster_size)) {
        return 0u;   /* 0 = 「问不出来」，不是 1，也不夹取成某一档 */
    }
    return cluster_size / (uint32_t)STFS_ST_SECTOR_BYTES;
}

uint32_t stfs_geo_payload_bytes(uint32_t cluster_size)
{
    if (!stfs_geo_cluster_size_valid(cluster_size)) {
        return 0u;
    }
    return cluster_size - (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
}

/* ------------------------------------------------------------------ */
/* 事实 B：宽度 vs 上界                                               */
/* ------------------------------------------------------------------ */

uint32_t stfs_geo_cluster_width_bytes(void)
{
    return (uint32_t)sizeof(stfs_cluster_t);
}

uint64_t stfs_geo_max_clusters(void)
{
    /* 策略值，与簇号宽度无关（理由见头文件 §3）。宽度变了只要求「重新评估」，
     * 而不是自动跟着变 —— 后者正是 0xFFFFFFFF 那次混用的来源。 */
    return STFS_GEO_MAX_CLUSTERS;
}

/* ------------------------------------------------------------------ */
/* 事实 C：换算规则                                                   */
/* ------------------------------------------------------------------ */

/* 取整档是否认识：不认识就拒，而不是「当 UP 用」（那会把未知档变成静默行为）。 */
static int geo_round_ok(uint32_t round)
{
    return (round == STFS_GEO_ROUND_UP || round == STFS_GEO_ROUND_DOWN ||
            round == STFS_GEO_ROUND_STRICT) ? 1 : 0;
}

/* 按取整档把 (bytes / unit) 折算成计数，并把「超策略上界」一并判掉。 */
static stfs_geo_reason_t geo_div_round(uint64_t bytes, uint64_t unit, uint32_t round,
                                       uint64_t *out_count)
{
    uint64_t q = bytes / unit;
    uint64_t r = bytes % unit;
    uint64_t n;

    if (round == STFS_GEO_ROUND_UP) {
        n = (r != 0u) ? (q + 1u) : q;
    } else if (round == STFS_GEO_ROUND_DOWN) {
        n = q;
    } else {
        if (r != 0u) {
            return STFS_GEO_NOT_INTEGRAL;
        }
        n = q;
    }
    if (n > STFS_GEO_MAX_CLUSTERS) {
        return STFS_GEO_OVER_MAX_CLUSTERS;
    }
    *out_count = n;
    return STFS_GEO_OK;
}

stfs_geo_reason_t stfs_geo_clusters_of_bytes(uint32_t cluster_size, uint64_t bytes,
                                             uint32_t round, uint64_t *out_clusters)
{
    uint64_t payload;

    if (out_clusters == NULL || !geo_round_ok(round)) {
        return STFS_GEO_BAD_ARGS;
    }
    if (!stfs_geo_cluster_size_valid(cluster_size)) {
        return STFS_GEO_NOT_FORMED;
    }
    payload = (uint64_t)cluster_size - (uint64_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
    return geo_div_round(bytes, payload, round, out_clusters);
}

stfs_geo_reason_t stfs_geo_clusters_of_span(uint32_t cluster_size, uint64_t bytes,
                                            uint32_t round, uint64_t *out_clusters)
{
    if (out_clusters == NULL || !geo_round_ok(round)) {
        return STFS_GEO_BAD_ARGS;
    }
    if (!stfs_geo_cluster_size_valid(cluster_size)) {
        return STFS_GEO_NOT_FORMED;
    }
    return geo_div_round(bytes, (uint64_t)cluster_size, round, out_clusters);
}

stfs_geo_reason_t stfs_geo_cluster_span(uint32_t cluster_size, uint64_t offset,
                                        uint64_t length, uint64_t *out_first,
                                        uint64_t *out_count)
{
    uint64_t payload;
    uint64_t last_byte;
    uint64_t first;
    uint64_t last;

    if (out_first == NULL || out_count == NULL) {
        return STFS_GEO_BAD_ARGS;
    }
    if (!stfs_geo_cluster_size_valid(cluster_size)) {
        return STFS_GEO_NOT_FORMED;
    }
    if (length == 0u) {
        /* 零长区间没有簇范围。返回 0 簇会让调用方把「什么都没做」当成「做完了」。 */
        return STFS_GEO_BAD_ARGS;
    }
    if (offset > (~(uint64_t)0u) - (length - 1u)) {
        return STFS_GEO_BAD_ARGS;   /* 末字节不可表示 */
    }
    payload = (uint64_t)cluster_size - (uint64_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
    last_byte = offset + (length - 1u);
    first = offset / payload;
    last = last_byte / payload;
    if (last >= STFS_GEO_MAX_CLUSTERS) {
        return STFS_GEO_OVER_MAX_CLUSTERS;
    }
    *out_first = first;
    *out_count = last - first + 1u;
    return STFS_GEO_OK;
}

stfs_geo_reason_t stfs_geo_clusters_from_segments(const stfs_st_segment_t *segments,
                                                  uint32_t segment_count,
                                                  uint32_t cluster_size,
                                                  uint32_t round,
                                                  uint64_t *out_clusters)
{
    uint64_t spc;
    uint64_t total = 0u;
    uint32_t i;

    if (out_clusters == NULL || !geo_round_ok(round)) {
        return STFS_GEO_BAD_ARGS;
    }
    if (!stfs_geo_cluster_size_valid(cluster_size)) {
        return STFS_GEO_NOT_FORMED;
    }
    if (segments == NULL) {
        return STFS_GEO_BAD_ARGS;
    }
    if (segment_count == 0u) {
        return STFS_GEO_NOT_FORMED;   /* 零段几何 = 没成形 */
    }
    if (segment_count > (uint32_t)STFS_STORAGE_MAX_SEGMENTS) {
        return STFS_GEO_BAD_ARGS;
    }
    spc = (uint64_t)cluster_size / (uint64_t)STFS_ST_SECTOR_BYTES;   /* 合法档 ⇒ 非 0 */
    for (i = 0u; i < segment_count; i++) {
        uint64_t secs = segments[i].sectors;
        uint64_t q = secs / spc;
        uint64_t r = secs % spc;
        uint64_t part;

        if (round == STFS_GEO_ROUND_UP) {
            part = (r != 0u) ? (q + 1u) : q;
        } else if (round == STFS_GEO_ROUND_DOWN) {
            part = q;   /* 段内余量留作对齐带（与 stfs_st_geometry_default 同口径） */
        } else {
            if (r != 0u) {
                return STFS_GEO_NOT_INTEGRAL;   /* 外来几何不是整簇 ⇒ 未成形 */
            }
            part = q;
        }
        if (part > STFS_GEO_MAX_CLUSTERS || total > STFS_GEO_MAX_CLUSTERS - part) {
            return STFS_GEO_OVER_MAX_CLUSTERS;   /* 先比较再相加，不让 64 位回绕兜底 */
        }
        total += part;
    }
    if (total == 0u) {
        return STFS_GEO_NOT_FORMED;   /* 零簇几何 = 没成形（不是「合法空卷」） */
    }
    *out_clusters = total;
    return STFS_GEO_OK;
}

stfs_geo_reason_t stfs_geo_bytes_of_sectors(uint64_t sectors, uint64_t *out_bytes)
{
    if (out_bytes == NULL) {
        return STFS_GEO_BAD_ARGS;
    }
    if (sectors > ((~(uint64_t)0u) / (uint64_t)STFS_ST_SECTOR_BYTES)) {
        return STFS_GEO_BAD_ARGS;   /* 溢出：这个扇区数没有对应的字节数 */
    }
    *out_bytes = sectors * (uint64_t)STFS_ST_SECTOR_BYTES;
    return STFS_GEO_OK;
}

stfs_geo_reason_t stfs_geo_sectors_of_bytes(uint64_t bytes, uint64_t *out_sectors)
{
    if (out_sectors == NULL) {
        return STFS_GEO_BAD_ARGS;
    }
    if ((bytes % (uint64_t)STFS_ST_SECTOR_BYTES) != 0u) {
        /* 不是扇区整数倍 ⇒ 这个字节偏移在扇区口径下**不可表示**。
         * 既不许四舍五入，也不许夹取：那是把「一张表的边界」当成「大概的位置」。 */
        return STFS_GEO_NOT_INTEGRAL;
    }
    *out_sectors = bytes / (uint64_t)STFS_ST_SECTOR_BYTES;
    return STFS_GEO_OK;
}

stfs_geo_reason_t stfs_geo_bytes_of_clusters(uint32_t cluster_size, uint64_t clusters,
                                             uint64_t *out_bytes)
{
    if (out_bytes == NULL) {
        return STFS_GEO_BAD_ARGS;
    }
    if (!stfs_geo_cluster_size_valid(cluster_size)) {
        return STFS_GEO_NOT_FORMED;
    }
    if (clusters > STFS_GEO_MAX_CLUSTERS) {
        return STFS_GEO_OVER_MAX_CLUSTERS;
    }
    if (clusters > ((~(uint64_t)0u) / (uint64_t)cluster_size)) {
        return STFS_GEO_BAD_ARGS;   /* 溢出 */
    }
    *out_bytes = clusters * (uint64_t)cluster_size;
    return STFS_GEO_OK;
}

stfs_geo_reason_t stfs_geo_disk_lba(uint64_t part_base_lba, uint64_t lba,
                                    uint64_t *out_disk_lba)
{
    if (out_disk_lba == NULL) {
        return STFS_GEO_BAD_ARGS;
    }
    if (part_base_lba > ((~(uint64_t)0u) - lba)) {
        return STFS_GEO_BAD_ARGS;   /* 地址不可表示 */
    }
    *out_disk_lba = part_base_lba + lba;
    return STFS_GEO_OK;
}

uint32_t stfs_geo_sectors_fit(uint64_t lba, uint64_t count, uint64_t capacity)
{
    /* 先比再算：`capacity - lba` 在 lba > capacity 时会回绕成巨大值（这正是要收掉的那类 bug）。 */
    if (lba > capacity) {
        return 0u;
    }
    if (count > (capacity - lba)) {
        return 0u;
    }
    return 1u;
}

stfs_geo_reason_t stfs_geo_reqmerge_scratch_bytes(uint32_t cluster_size, uint64_t *out_bytes)
{
    if (out_bytes == NULL) {
        return STFS_GEO_BAD_ARGS;
    }
    if (!stfs_geo_cluster_size_valid(cluster_size)) {
        return STFS_GEO_NOT_FORMED;
    }
    /* 唯一公式在这里（宏本身在 `storage.h`）：本函数只负责类型与拒绝分类，
     * 不许把 `cs × (1 + ceil(窗口/载荷))` 再写一遍 —— 那正是本函数要消灭的那类副本。 */
    *out_bytes = (uint64_t)STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(cluster_size);
    return STFS_GEO_OK;
}
