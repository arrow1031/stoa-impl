/*
 * refcount.c — StFS 独立原型 E0：extent 引用计数表实现（纯数据结构）
 *
 * 设计见 refcount.h。排序数组 + 二分查找：容量小、零动态分配、可确定性复跑；
 * 生产接入若实测查找成为热点，再换哈希/分桶——接口不变（见提案 §6）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "refcount.h"
#include <string.h>

static refc_status_t extent_ok(const refc_table_t *t, uint64_t first, uint32_t clusters)
{
    uint64_t end;

    if (clusters == 0u) {
        return REFC_ERR_BADARG;
    }
    end = first + (uint64_t)clusters;
    if (end < first) {
        return REFC_ERR_BADARG; /* 加法溢出 */
    }
    if (t->cluster_capacity != 0u && end > t->cluster_capacity) {
        return REFC_ERR_RANGE;
    }
    return REFC_OK;
}

/* 第一个 first >= key 的位置。*out_found=1 表示该位置正好 first==key。 */
static uint32_t lower_bound(const refc_table_t *t, uint64_t key, uint32_t *out_found)
{
    uint32_t lo = 0u;
    uint32_t hi = t->count;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (t->entries[mid].first < key) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    *out_found = (lo < t->count && t->entries[lo].first == key) ? 1u : 0u;
    return lo;
}

refc_status_t refc_init(refc_table_t *t, refc_entry_t *entries, uint32_t capacity,
                        uint64_t cluster_capacity)
{
    if (t == NULL || entries == NULL || capacity == 0u) {
        return REFC_ERR_BADARG;
    }
    memset(t, 0, sizeof(*t));
    t->entries = entries;
    t->capacity = capacity;
    t->cluster_capacity = cluster_capacity;
    return REFC_OK;
}

void refc_reset(refc_table_t *t)
{
    if (t == NULL) {
        return;
    }
    t->count = 0u;
    t->n_retain = 0u;
    t->n_release = 0u;
    t->n_reap = 0u;
    t->n_underflow = 0u;
}

refc_status_t refc_retain(refc_table_t *t, uint64_t first, uint32_t clusters)
{
    refc_status_t rc;
    uint32_t pos;
    uint32_t found = 0u;

    if (t == NULL || t->entries == NULL) {
        return REFC_ERR_BADARG;
    }
    rc = extent_ok(t, first, clusters);
    if (rc != REFC_OK) {
        return rc;
    }
    pos = lower_bound(t, first, &found);
    if (found != 0u) {
        refc_entry_t *e = &t->entries[pos];
        if (e->clusters != clusters) {
            return REFC_ERR_RANGE; /* 同首簇、不同长度：键冲突 */
        }
        if (e->refs == 0u) {
            return REFC_ERR_ZERO;  /* 已归零未 reap：先回收再重新分配 */
        }
        if (e->refs == UINT32_MAX) {
            return REFC_ERR_OVERFLOW;
        }
        e->refs += 1u;
        t->n_retain += 1u;
        return REFC_OK;
    }
    if (t->count >= t->capacity) {
        return REFC_ERR_NOSPACE;
    }
    /* 不重叠：前一项的尾 <= 新首；新尾 <= 后一项的首（相邻允许）。 */
    if (pos > 0u) {
        const refc_entry_t *p = &t->entries[pos - 1u];
        if (p->first + (uint64_t)p->clusters > first) {
            return REFC_ERR_OVERLAP;
        }
    }
    if (pos < t->count) {
        if (first + (uint64_t)clusters > t->entries[pos].first) {
            return REFC_ERR_OVERLAP;
        }
    }
    if (pos < t->count) {
        memmove(&t->entries[pos + 1u], &t->entries[pos],
                (size_t)(t->count - pos) * sizeof(t->entries[0]));
    }
    t->entries[pos].first = first;
    t->entries[pos].clusters = clusters;
    t->entries[pos].refs = 1u;
    t->count += 1u;
    t->n_retain += 1u;
    return REFC_OK;
}

refc_status_t refc_release(refc_table_t *t, uint64_t first, uint32_t clusters,
                           uint32_t *out_refs)
{
    uint32_t pos;
    uint32_t found = 0u;
    refc_entry_t *e;
    refc_status_t rc;

    if (t == NULL || t->entries == NULL) {
        return REFC_ERR_BADARG;
    }
    rc = extent_ok(t, first, clusters);
    if (rc != REFC_OK) {
        return rc;
    }
    pos = lower_bound(t, first, &found);
    if (found == 0u) {
        t->n_underflow += 1u;
        return REFC_ERR_UNDERFLOW; /* 释放从未 retain 的 extent */
    }
    e = &t->entries[pos];
    if (e->clusters != clusters) {
        return REFC_ERR_RANGE;
    }
    if (e->refs == 0u) {
        t->n_underflow += 1u;
        return REFC_ERR_UNDERFLOW; /* 重复释放 */
    }
    e->refs -= 1u;
    t->n_release += 1u;
    if (out_refs != NULL) {
        *out_refs = e->refs;
    }
    return REFC_OK;
}

refc_status_t refc_reap(refc_table_t *t, uint64_t first, uint32_t clusters)
{
    uint32_t pos;
    uint32_t found = 0u;
    refc_status_t rc;

    if (t == NULL || t->entries == NULL) {
        return REFC_ERR_BADARG;
    }
    rc = extent_ok(t, first, clusters);
    if (rc != REFC_OK) {
        return rc;
    }
    pos = lower_bound(t, first, &found);
    if (found == 0u) {
        return REFC_ERR_NOTFOUND;
    }
    if (t->entries[pos].clusters != clusters) {
        return REFC_ERR_RANGE;
    }
    if (t->entries[pos].refs != 0u) {
        return REFC_ERR_RANGE; /* 还有人引用：不许删条目 */
    }
    if (pos + 1u < t->count) {
        memmove(&t->entries[pos], &t->entries[pos + 1u],
                (size_t)(t->count - pos - 1u) * sizeof(t->entries[0]));
    }
    t->count -= 1u;
    t->n_reap += 1u;
    return REFC_OK;
}

refc_status_t refc_query(const refc_table_t *t, uint64_t first, uint32_t clusters,
                         uint32_t *out_refs)
{
    uint32_t pos;
    uint32_t found = 0u;
    refc_status_t rc;

    if (t == NULL || t->entries == NULL || out_refs == NULL) {
        return REFC_ERR_BADARG;
    }
    rc = extent_ok(t, first, clusters);
    if (rc != REFC_OK) {
        return rc;
    }
    pos = lower_bound(t, first, &found);
    if (found == 0u) {
        return REFC_ERR_NOTFOUND;
    }
    if (t->entries[pos].clusters != clusters) {
        return REFC_ERR_RANGE;
    }
    *out_refs = t->entries[pos].refs;
    return REFC_OK;
}

refc_status_t refc_check(const refc_table_t *t)
{
    uint32_t i;

    if (t == NULL || (t->capacity != 0u && t->entries == NULL)) {
        return REFC_ERR_BADARG;
    }
    if (t->count > t->capacity) {
        return REFC_ERR_BADARG;
    }
    for (i = 0u; i < t->count; i++) {
        const refc_entry_t *e = &t->entries[i];
        refc_status_t rc = extent_ok(t, e->first, e->clusters);

        if (rc != REFC_OK) {
            return rc;
        }
        if (i > 0u) {
            const refc_entry_t *p = &t->entries[i - 1u];
            if (p->first + (uint64_t)p->clusters > e->first) {
                return REFC_ERR_OVERLAP;
            }
        }
    }
    return REFC_OK;
}

uint32_t refc_live_count(const refc_table_t *t)
{
    uint32_t i;
    uint32_t n = 0u;

    if (t == NULL || t->entries == NULL) {
        return 0u;
    }
    for (i = 0u; i < t->count; i++) {
        if (t->entries[i].refs != 0u) {
            n += 1u;
        }
    }
    return n;
}

uint64_t refc_live_clusters(const refc_table_t *t)
{
    uint32_t i;
    uint64_t n = 0u;

    if (t == NULL || t->entries == NULL) {
        return 0u;
    }
    for (i = 0u; i < t->count; i++) {
        if (t->entries[i].refs != 0u) {
            n += (uint64_t)t->entries[i].clusters;
        }
    }
    return n;
}

refc_status_t refc_rebuild(refc_table_t *t, const refc_edge_t *edges, uint32_t n_edges)
{
    uint32_t i;
    refc_status_t rc;

    if (t == NULL || (n_edges != 0u && edges == NULL)) {
        return REFC_ERR_BADARG;
    }
    refc_reset(t);
    for (i = 0u; i < n_edges; i++) {
        rc = refc_retain(t, edges[i].first, edges[i].clusters);
        if (rc != REFC_OK) {
            return rc;
        }
    }
    return REFC_OK;
}

/* ==========================================================================
 * 事务（undo 日志）
 * ========================================================================== */

refc_status_t refc_txn_begin(refc_txn_t *tx, refc_table_t *t)
{
    if (tx == NULL || t == NULL || t->entries == NULL) {
        return REFC_ERR_BADARG;
    }
    if (tx->active != 0u) {
        return REFC_ERR_TXN;
    }
    memset(tx, 0, sizeof(*tx));
    tx->table = t;
    tx->active = 1u;
    return REFC_OK;
}

static refc_status_t txn_record(refc_txn_t *tx, uint64_t first, uint32_t clusters)
{
    refc_table_t *t = tx->table;
    refc_txn_op_t *op;
    uint32_t pos;
    uint32_t found = 0u;

    if (tx->op_count >= REFC_TXN_MAX_OPS) {
        return REFC_ERR_TXN;
    }
    pos = lower_bound(t, first, &found);
    op = &tx->ops[tx->op_count];
    op->first = first;
    op->clusters = clusters;
    if (found != 0u) {
        if (t->entries[pos].clusters != clusters) {
            return REFC_ERR_RANGE;
        }
        op->old_exists = 1u;
        op->old_refs = t->entries[pos].refs;
    } else {
        op->old_exists = 0u;
        op->old_refs = 0u;
    }
    return REFC_OK;
}

static refc_status_t txn_push(refc_txn_t *tx)
{
    if (tx->op_count >= REFC_TXN_MAX_OPS) {
        return REFC_ERR_TXN;
    }
    tx->op_count += 1u;
    return REFC_OK;
}

refc_status_t refc_txn_retain(refc_txn_t *tx, uint64_t first, uint32_t clusters)
{
    refc_status_t rc;

    if (tx == NULL || tx->active == 0u || tx->table == NULL) {
        return REFC_ERR_TXN;
    }
    if (tx->op_count >= REFC_TXN_MAX_OPS) {
        return REFC_ERR_TXN;
    }
    rc = txn_record(tx, first, clusters);
    if (rc != REFC_OK) {
        return rc;
    }
    rc = refc_retain(tx->table, first, clusters);
    if (rc != REFC_OK) {
        return rc;
    }
    return txn_push(tx);
}

refc_status_t refc_txn_release(refc_txn_t *tx, uint64_t first, uint32_t clusters,
                               uint32_t *out_refs)
{
    refc_status_t rc;

    if (tx == NULL || tx->active == 0u || tx->table == NULL) {
        return REFC_ERR_TXN;
    }
    if (tx->op_count >= REFC_TXN_MAX_OPS) {
        return REFC_ERR_TXN;
    }
    rc = txn_record(tx, first, clusters);
    if (rc != REFC_OK) {
        return rc;
    }
    rc = refc_release(tx->table, first, clusters, out_refs);
    if (rc != REFC_OK) {
        return rc;
    }
    return txn_push(tx);
}

refc_status_t refc_txn_commit(refc_txn_t *tx)
{
    if (tx == NULL || tx->active == 0u) {
        return REFC_ERR_TXN;
    }
    tx->op_count = 0u;
    tx->active = 0u;
    return REFC_OK;
}

refc_status_t refc_txn_rollback(refc_txn_t *tx)
{
    refc_table_t *t;
    uint32_t i;

    if (tx == NULL || tx->active == 0u || tx->table == NULL) {
        return REFC_ERR_TXN;
    }
    t = tx->table;
    for (i = tx->op_count; i > 0u; i--) {
        const refc_txn_op_t *op = &tx->ops[i - 1u];
        uint32_t pos;
        uint32_t found = 0u;

        pos = lower_bound(t, op->first, &found);
        if (found == 0u) {
            return REFC_ERR_TXN; /* undo 找不到条目：表已被外部改动 */
        }
        if (t->entries[pos].clusters != op->clusters) {
            return REFC_ERR_TXN;
        }
        if (op->old_exists != 0u) {
            t->entries[pos].refs = op->old_refs;
        } else {
            if (pos + 1u < t->count) {
                memmove(&t->entries[pos], &t->entries[pos + 1u],
                        (size_t)(t->count - pos - 1u) * sizeof(t->entries[0]));
            }
            t->count -= 1u;
        }
    }
    tx->op_count = 0u;
    tx->active = 0u;
    return REFC_OK;
}
