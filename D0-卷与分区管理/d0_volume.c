/*
 * d0_volume.c — 创建 / 移除 / 空间调整的边界判定实现
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。契约与"不越权"边界见 `d0_volume.h`。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_volume.h"
#include "d0_geometry.h"

static void d0_zero(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0u; i < n; ++i) {
        b[i] = 0u;
    }
}

/*
 * 半开区间 `[s, s+c)` 的重叠判定。
 *
 * 相邻（`s1 + c1 == s2`）必须判为**不重叠**——这是最容易写成闭区间的地方，
 * `AC-D0.20` 的负对照专打它。
 */
static int d0_extent_overlap(uint64_t s1, uint64_t c1, uint64_t s2, uint64_t c2)
{
    uint64_t e1 = s1 + c1;
    uint64_t e2 = s2 + c2;
    if (s1 < e2 && s2 < e1) {
        return 1;
    }
    return 0;
}

stfs_status_t d0_volume_init(d0_part_set_t *set)
{
    if (set == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    d0_zero(set, sizeof(*set));
    return STFS_OK;
}

stfs_status_t d0_volume_create(d0_part_set_t *set, const d0_partition_t *req,
                               const d0_geometry_t *g, const d0_usable_t *usable)
{
    uint32_t i;
    stfs_status_t rc;

    if (set == NULL || req == NULL || g == NULL || usable == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (set->count >= D0_MAX_PARTITIONS) {
        return STFS_ERR_NO_SPACE;
    }
    /* 对齐 + 越界（不自动取整：取整会让上层读到错误位置而全链路无报错） */
    rc = d0_geometry_check_extent(g, usable, req->start_lba, req->count);
    if (rc != STFS_OK) {
        return rc;
    }
    for (i = 0u; i < set->count; ++i) {
        if (d0_extent_overlap(req->start_lba, req->count,
                              set->parts[i].start_lba, set->parts[i].count) != 0) {
            return STFS_ERR_ALREADY_EXISTS;
        }
    }
    set->parts[set->count] = *req;
    set->parts[set->count].present = 1u;
    set->count += 1u;
    return STFS_OK;
}

stfs_status_t d0_volume_remove(d0_part_set_t *set, uint32_t index, d0_gap_t *out_gap)
{
    uint32_t i;

    if (set == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (index >= set->count) {
        return STFS_ERR_NOT_FOUND;      /* 移除不存在的分区：明确报错 */
    }
    if (out_gap != NULL) {
        out_gap->start_lba = set->parts[index].start_lba;
        out_gap->count = set->parts[index].count;
    }
    /* 只把该槽移出：其余分区的 start_lba / count **一字不改**
     * （不自动合并空洞、不扩邻——AC-D0.21 的负对照）。 */
    for (i = index; (i + 1u) < set->count; ++i) {
        set->parts[i] = set->parts[i + 1u];
    }
    set->count -= 1u;
    d0_zero(&set->parts[set->count], sizeof(set->parts[0]));
    return STFS_OK;
}

stfs_status_t d0_volume_resize(d0_part_set_t *set, uint32_t index, uint64_t new_count,
                               uint64_t used_lbas, const d0_usable_t *usable)
{
    d0_partition_t *p;
    uint64_t new_last;
    uint32_t i;

    if (set == NULL || usable == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (index >= set->count) {
        return STFS_ERR_NOT_FOUND;
    }
    if (new_count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    p = &set->parts[index];
    /* 缩：新长度必须仍然容得下调用方给出的"已用空间"
     *（`D0` 只校验、不自行读文件系统元数据，AC-D0.23）。 */
    if (new_count < used_lbas) {
        return STFS_ERR_INVALID_ARG;
    }
    if (p->start_lba > (UINT64_MAX - new_count)) {
        return STFS_ERR_INVALID_ARG;
    }
    new_last = p->start_lba + new_count - 1u;
    /* 越界：GPT 的上限已含 LastUsableLBA 与备份表区（见 d0_geometry） */
    if (new_last > usable->last_usable_lba) {
        return STFS_ERR_INVALID_ARG;
    }
    if (new_last < usable->first_usable_lba) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 扩：不得与其它分区重叠（半开区间，相邻允许） */
    for (i = 0u; i < set->count; ++i) {
        if (i == index) {
            continue;
        }
        if (d0_extent_overlap(p->start_lba, new_count,
                              set->parts[i].start_lba, set->parts[i].count) != 0) {
            return STFS_ERR_ALREADY_EXISTS;
        }
    }
    p->count = new_count;
    return STFS_OK;
}

stfs_status_t d0_volume_gaps(const d0_part_set_t *set, const d0_usable_t *usable,
                             d0_gap_report_t *out)
{
    uint64_t cursor;
    uint32_t i;

    if (set == NULL || usable == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (usable->last_usable_lba < usable->first_usable_lba) {
        return STFS_ERR_INVALID_ARG;
    }
    d0_zero(out, sizeof(*out));

    cursor = usable->first_usable_lba;
    while (cursor <= usable->last_usable_lba) {
        uint64_t covered_end = cursor;
        uint64_t next = usable->last_usable_lba + 1u;
        int covered = 0;

        /* cursor 落在某个分区内 ⇒ 跳到该分区的末尾（相邻分区合并着跳） */
        for (i = 0u; i < set->count; ++i) {
            uint64_t s = set->parts[i].start_lba;
            uint64_t e = s + set->parts[i].count;
            if (s <= cursor && cursor < e) {
                covered = 1;
                if (e > covered_end) {
                    covered_end = e;
                }
            }
        }
        if (covered != 0) {
            cursor = covered_end;
            continue;
        }
        /* cursor 是空闲起点：下一个分区起始就是本空洞的终点 */
        for (i = 0u; i < set->count; ++i) {
            uint64_t s = set->parts[i].start_lba;
            if (s > cursor && s < next) {
                next = s;
            }
        }
        if (out->count >= D0_MAX_GAPS) {
            return STFS_ERR_NO_SPACE;
        }
        out->gaps[out->count].start_lba = cursor;
        out->gaps[out->count].count = next - cursor;
        out->count += 1u;
        out->total_free += (next - cursor);
        cursor = next;
    }
    return STFS_OK;
}
