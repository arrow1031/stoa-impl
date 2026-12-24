/*
 * journal_alloc.c — 开发包 50：日志区落位（物理分散 + ≥1 簇隔离带）
 * ============================================================================
 *
 * 职责（`AC-50.4`）：设计稿 §3.5 与 §11.1 是同一条设计的两种表述——
 *   子文件夹日志区按**独立 extent** 分配、日志区之间预留 **≥1 簇隔离带**、
 *   物理距离**尽量远**（外圈 / 中圈 / 内圈分布）、恢复时按物理区域分片扫描。
 *
 * 由此推出本文件最重要的一条实现立场：
 *   **日志区落位不能是首次适配**。首次适配会把连续分配的几个日志区挤在
 *   同一个物理区域，于是"某一区域整片坏掉"就同时带走上层的多个日志区——
 *   那正是设计稿要用"物理分散"规避的事。故本文件的选位是**按区域轮转**。
 *
 * 分工（与包 70 的边界，也是本包最容易越界的一处）：
 *   · 空闲池（哪些簇空闲、紧急保留 5%、延迟释放、坏道跳过）**归包 70**；
 *   · 日志区落在哪个区域、要与邻居隔多远，**归本包**。
 *   因此本文件**不持有任何分配状态**：入参是一份只读的空闲区清单与一份
 *   避让清单，出参是一个区间。没有第二份空闲账本，也就没有与 70 漂移的可能
 *   （`10-公共约定` §14.4）。
 *
 * 与包 40 的关系：`40` 只有"向宿主申请 N 个簇"的钩子（`meta.h` 的
 * `alloc_clusters`），它不表达"要分散、要隔离"。所以本包必须在拿到区间**之前**
 * 就把约束表达出来——这正是 `stfs_journal_plan_alloc()` 的位置：调用方用它
 * 先定落位，再把该区间交给 70 落账。**不新建第二套分配器。**
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "journal.h"

/* freestanding：UEFI 目标没有 `<string.h>`（CI #54 红的原因：本地 Windows 借到宿主头才"看起来过"，
 * Linux runner 直接 `'string.h' file not found`）。照 `journal_layout.c` 的既有做法用显式循环清零。 */
static void ja_zero(void *ptr, size_t n)
{
    uint8_t *p = (uint8_t *)ptr;
    size_t i;

    for (i = 0u; i < n; i++) {
        p[i] = 0u;
    }
}

/* ==========================================================================
 * 0. 内部助手
 * ========================================================================== */

/** 区间是否为空 / 合法。 */
static int ja_range_ok(const stfs_journal_range_t *r)
{
    return (r != NULL) && (r->clusters != 0u);
}

/** 区间终点（半开；用 64 位算，避免 32 位回绕）。 */
static uint64_t ja_end(const stfs_journal_range_t *r)
{
    return (uint64_t)r->start_cluster + (uint64_t)r->clusters;
}

/** 区域终点（半开）。 */
static uint64_t ja_zone_end(const stfs_journal_zone_t *z)
{
    return (uint64_t)z->start_cluster + (uint64_t)z->clusters;
}

/**
 * 与**这一个**避让区间是否满足隔离带（或本来就是同一个区间）。
 *
 * 判据（三条，次序有讲究）：
 *   1. **先看重叠**：两个半开区间一旦有交集，就不可能满足隔离带（隔离带 ≥ 1 簇，
 *      重叠意味着间距 0）——直接判不通过。
 *   2. 再判方向：`r.end + iso ≤ x.start`（我在前）或 `x.end + iso ≤ r.start`（我在后）。
 *   3. **完全相同的区间算通过**（但只在"它就是那一个"的意义上）。
 *
 * 第 1 条是这版修掉的真缺陷：原实现把"起点与簇数都相同"当成"同一个日志区"直接放行，
 * 于是**恰好落在已被占用区间上的候选**（起点与长度都撞上）会被当成"与我同名、无需隔离"
 * 而被接受——查表用例实测到过（`exclude=[0,8)`、候选恰好 `[0,8)` 时报落位成功）。
 * 现在重叠优先：只有"不是重叠、只是同一对坐标"时那条例外才有意义。
 */
static int ja_isolated_from(const stfs_journal_range_t *r, uint64_t iso,
                            const stfs_journal_range_t *x)
{
    if (ja_end(r) > (uint64_t)x->start_cluster && ja_end(x) > (uint64_t)r->start_cluster) {
        return 0; /* 有交集：无论坐标是否相同，都不满足隔离带 */
    }
    if (ja_end(r) + iso <= (uint64_t)x->start_cluster) {
        return 1;
    }
    if (ja_end(x) + iso <= (uint64_t)r->start_cluster) {
        return 1;
    }
    return 0;
}

/** 候选区间与全部避让区间是否都满足隔离带。 */
static int ja_isolated(const stfs_journal_range_t *r, uint64_t iso,
                       const stfs_journal_range_t *exclude, uint32_t exclude_count)
{
    uint32_t i;

    for (i = 0u; i < exclude_count; i++) {
        if (!ja_isolated_from(r, iso, &exclude[i])) {
            return 0;
        }
    }
    return 1;
}

/** 候选区间是否完整落在该区域之内。 */
static int ja_inside_zone(const stfs_journal_range_t *r, const stfs_journal_zone_t *z)
{
    if (z->clusters == 0u) {
        return 0;
    }
    if ((uint64_t)r->start_cluster < (uint64_t)z->start_cluster) {
        return 0;
    }
    return ja_end(r) <= ja_zone_end(z);
}

/** 候选区间是否与某一段**空闲区**相符（不许落在空闲清单之外）。 */
static int ja_within_free(const stfs_journal_range_t *r, const stfs_journal_range_t *free_ranges,
                          uint32_t free_count)
{
    uint32_t i;

    if (free_ranges == NULL || free_count == 0u) {
        return 0;
    }
    for (i = 0u; i < free_count; i++) {
        const stfs_journal_range_t *f = &free_ranges[i];

        if (!ja_range_ok(f)) {
            continue;
        }
        if (r->start_cluster >= f->start_cluster && ja_end(r) <= ja_end(f)) {
            return 1;
        }
    }
    return 0;
}

stfs_status_t stfs_journal_zone_of(const stfs_journal_zone_t *zones, uint32_t zone_count,
                                   stfs_cluster_t cluster, uint32_t *out_index)
{
    uint32_t i;

    if (zones == NULL || out_index == NULL || zone_count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < zone_count; i++) {
        if (zones[i].clusters == 0u) {
            continue;
        }
        if ((uint64_t)cluster >= (uint64_t)zones[i].start_cluster &&
            (uint64_t)cluster < ja_zone_end(&zones[i])) {
            *out_index = i;
            return STFS_OK;
        }
    }
    return STFS_ERR_NOT_FOUND;
}

/* ==========================================================================
 * 1. 落位（按区域轮转 + 隔离带）
 * ========================================================================== */

/**
 * 在区域 `z` 内找一个满足全部约束的区间。
 *
 * 起点取"该区域里第一个 >= 区域起点的、不与避让区间冲突的位置"：
 *   · 与某条避让区间冲突时，把起点推到"该避让区间的终点 + 隔离带"再试；
 *   · 推出区域之外、或推来的位置不在空闲清单里，本区域本轮就放弃
 *     （返回 `STFS_ERR_NOT_FOUND`，由调用方轮转到下一个区域）。
 * 这一版**不做更细的装箱**：设计稿要的是"散开 + 隔离"，不是"填满"。
 */
static stfs_status_t ja_find_in_zone(const stfs_journal_zone_t *z, uint32_t clusters,
                                     uint64_t iso, const stfs_journal_range_t *exclude,
                                     uint32_t exclude_count,
                                     const stfs_journal_range_t *free_ranges,
                                     uint32_t free_count, stfs_journal_range_t *out)
{
    stfs_cluster_t start = z->start_cluster;
    /* 每条避让区间最多把起点右推一次；再加一次收尾判断，上界足够且一定终止。 */
    uint32_t guard_max = (exclude_count == 0u) ? 2u : (exclude_count + 2u);
    uint32_t guard;

    for (guard = 0u; guard < guard_max; guard++) {
        stfs_journal_range_t cand;
        uint32_t i;
        int moved = 0;

        if ((uint64_t)start + (uint64_t)clusters > ja_zone_end(z)) {
            return STFS_ERR_NOT_FOUND; /* 推到区域外：本区域本轮没有位置 */
        }
        cand.start_cluster = start;
        cand.clusters = clusters;
        cand.reserved0 = 0u;
        cand.reserved1 = 0u;
        for (i = 0u; i < exclude_count; i++) {
            const stfs_journal_range_t *x = &exclude[i];

            if (!ja_range_ok(x)) {
                continue;
            }
            if (ja_isolated_from(&cand, iso, x)) {
                continue;
            }
            /* 冲突：把起点推到该避让区间的终点 + 隔离带，然后整轮重来。 */
            start = (stfs_cluster_t)(ja_end(x) + iso);
            moved = 1;
            break;
        }
        if (moved != 0) {
            continue;
        }
        if (!ja_within_free(&cand, free_ranges, free_count)) {
            /* 位置在区域内、也满足隔离带，但空闲清单里没有这一段：
               本区域放弃——**不猜、不越权**，也**不把它当成"全盘没有位置"**。 */
            return STFS_ERR_NOT_FOUND;
        }
        *out = cand;
        return STFS_OK;
    }
    return STFS_ERR_NOT_FOUND; /* 推到区域外 */
}

stfs_status_t stfs_journal_plan_alloc(const stfs_journal_alloc_request_t *req,
                                      stfs_journal_alloc_result_t *out)
{
    uint64_t iso;
    uint32_t i;

    if (req == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->struct_size < (uint32_t)sizeof(stfs_journal_alloc_request_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->clusters == 0u || req->zones == NULL || req->zone_count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->exclude_count != 0u && req->exclude == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->free_count != 0u && req->free_ranges == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 隔离带的下限是**规范值 1 簇**（10-公共约定 §3）；给 0 不算"关掉约束"，
       而是非法输入——否定一条规范要求只能是显式的裁定，不能靠传 0 悄悄绕过。 */
    if (req->isolation_clusters < STFS_JOURNAL_ISOLATION_MIN_CLUSTERS) {
        return STFS_ERR_INVALID_ARG;
    }
    iso = (uint64_t)req->isolation_clusters;

    ja_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    /*
     * 按区域轮转：从 cursor 指定的区域开始，逐个区域试。
     * 这正是"物理分散"的落法——**不是**从卷头开始首次适配。
     */
    for (i = 0u; i < req->zone_count; i++) {
        uint32_t zi = (req->cursor + i) % req->zone_count;
        stfs_journal_range_t cand;
        stfs_status_t rc;

        if (req->zones[zi].clusters == 0u) {
            continue; /* 该区域没有可用簇（如落在保留区内） */
        }
        rc = ja_find_in_zone(&req->zones[zi], req->clusters, iso, req->exclude,
                             req->exclude_count, req->free_ranges, req->free_count, &cand);
        if (rc != STFS_OK) {
            continue;
        }
        /* 双保险：候选必须真的落在所选区域内（ja_find_in_zone 已判，这里不重写规则，
           只做一次断言式的复核——错的话是本文件内部的矛盾，不是调用方的输入问题）。 */
        if (!ja_inside_zone(&cand, &req->zones[zi]) ||
            !ja_isolated(&cand, iso, req->exclude, req->exclude_count)) {
            return STFS_ERR_CORRUPT;
        }
        out->range = cand;
        out->zone_index = zi;
        out->cursor_next = (zi + 1u) % req->zone_count;
        return STFS_OK;
    }
    return STFS_ERR_NO_SPACE;
}
