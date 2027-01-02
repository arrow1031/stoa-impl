/*
 * block.c — 包 70（文件块与分配）· 批 70-D
 * 文件夹块迁入路径（按源顺序写、不调整理、天然紧凑）+ 封块判定。
 *
 * 纪律：无动态分配、无运行期断言、不含宿主头。
 */

#include "stfs_block_alloc.h"

stfs_blk_status_t stfs_block_frag_permille(uint64_t used_clusters,
                                           uint64_t gap_clusters,
                                           uint64_t *permille_out)
{
    if (permille_out == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (used_clusters == 0u) {
        *permille_out = 0u;
        return STFS_BLK_OK;
    }
    if (gap_clusters > (~(uint64_t)0) / 1000u) {
        return STFS_BLK_ERR_BADARG;
    }
    *permille_out = (gap_clusters * 1000u) / used_clusters;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_block_migrate_in(const stfs_block_migrate_request_t *req,
                                        stfs_block_migrate_result_t *out)
{
    uint64_t total;
    uint64_t i;
    uint64_t offset;
    uint64_t j;
    uint64_t gap;
    stfs_blk_status_t st;

    if (req == 0 || out == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->states == 0 || req->entries == 0 || req->write_fn == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->block_clusters == 0u || req->start_cluster >= req->block_clusters) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->entry_count == 0u) {
        out->entries_written = 0u;
        out->used_clusters = 0u;
        out->gap_clusters = 0u;
        return STFS_BLK_OK;
    }

    /* 预校验：所有条目必须非零，且总簇数不得超过块容量。 */
    total = 0u;
    for (i = 0u; i < req->entry_count; i++) {
        if (req->entries[i].cluster_count == 0u) {
            return STFS_BLK_ERR_BADARG;
        }
        if (total > req->block_clusters - req->start_cluster) {
            return STFS_BLK_ERR_NO_FREE;
        }
        if (req->entries[i].cluster_count >
            req->block_clusters - req->start_cluster - total) {
            return STFS_BLK_ERR_NO_FREE;
        }
        total += req->entries[i].cluster_count;
    }

    /* 预校验：目标区间必须全部为空闲，避免覆盖已用簇。 */
    for (i = 0u; i < total; i++) {
        if (req->states[req->start_cluster + i] != STFS_CLUSTER_FREE) {
            return STFS_BLK_ERR_STATE;
        }
    }

    /* 按源顺序逐项写入，不调用整理钩子。 */
    offset = 0u;
    for (i = 0u; i < req->entry_count; i++) {
        st = req->write_fn(req->write_ctx, i,
                           req->start_cluster + offset,
                           req->entries[i].cluster_count);
        if (st != STFS_BLK_OK) {
            return st;
        }
        for (j = 0u; j < req->entries[i].cluster_count; j++) {
            req->states[req->start_cluster + offset + j] = STFS_CLUSTER_USED;
        }
        offset += req->entries[i].cluster_count;
    }

    out->entries_written = (uint64_t)req->entry_count;
    out->used_clusters = total;

    /* 计算块内空隙：最后一个已用簇之前的所有空闲簇。 */
    gap = 0u;
    for (i = req->start_cluster; i < req->start_cluster + total; i++) {
        if (req->states[i] == STFS_CLUSTER_FREE) {
            gap++;
        }
    }
    out->gap_clusters = gap;

    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_block_seal_check(const stfs_block_seal_request_t *req,
                                        stfs_block_seal_result_t *out)
{
    uint8_t by_journal;
    uint8_t by_subfolders;

    if (req == 0 || out == 0 || req->state_slot == 0) {
        return STFS_BLK_ERR_BADARG;
    }

    by_journal = (req->journal_used >= req->journal_threshold) ? 1u : 0u;
    by_subfolders = (req->subfolder_count > req->subfolder_limit) ? 1u : 0u;

    out->block_id = req->block_id;
    out->journal_used = req->journal_used;
    out->subfolder_count = req->subfolder_count;

    if (by_journal != 0u) {
        *req->state_slot = STFS_BLOCK_SEALED;
        out->sealed = 1u;
        out->reason = STFS_SEAL_BY_JOURNAL;
        return STFS_BLK_OK;
    }
    if (by_subfolders != 0u) {
        *req->state_slot = STFS_BLOCK_SEALED;
        out->sealed = 1u;
        out->reason = STFS_SEAL_BY_SUBFOLDERS;
        return STFS_BLK_OK;
    }

    /* 未达阈值：不得封块，状态一字不改。 */
    out->sealed = 0u;
    out->reason = STFS_SEAL_NOT_TRIGGERED;
    return STFS_BLK_OK;
}


/* ==========================================================================
 * 紧凑化判定（度量「块内空隙簇数」，不改状态）
 * ========================================================================== */

stfs_blk_status_t stfs_compact_tail_gap(const stfs_compact_request_t *req,
                                        stfs_compact_result_t *out)
{
    uint64_t i;
    uint64_t used = 0u;
    uint64_t tail = 0u;

    if (req == NULL || out == NULL) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->states == NULL || req->clusters == 0u) {
        return STFS_BLK_ERR_BADARG;
    }
    out->used_clusters = 0u;
    out->tail_gap_clusters = 0u;
    out->needs_compact = 0u;

    for (i = 0u; i < req->clusters; i++) {
        if (req->states[i] == STFS_CLUSTER_USED) {
            used++;
            tail = 0u;                       /* 遇到已用簇 ⇒ 尾部空隙清零 */
        } else {
            tail++;                          /* FREE / DELAYED 都算"空隙"（都不承载数据） */
        }
    }
    out->used_clusters = used;
    out->tail_gap_clusters = tail;
    /* 天然紧凑 == 尾部无空隙；尾部有洞即"需要紧凑化"（判定，不做动作）。 */
    out->needs_compact = (tail != 0u) ? 1u : 0u;
    return STFS_BLK_OK;
}
