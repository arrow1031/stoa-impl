/*
 * refcount.c — StFS 开发包 40（元数据引擎）：extent 入边引用计数表（**纯数据结构**）
 * ============================================================================
 *
 * 这是什么：F1.1b（COW 克隆 + 引用计数）落地的记账单元——按"分配单元
 * （extent = first_cluster + clusters）"记账、计数"入边引用条数"的索引表。
 * 算法取自独立原型 `E0-引用计数/refcount.c`（commit b48d85f，35148 checks / 0 fail），
 * 本文件是它在 40 包内的生产化形态：命名空间、状态码、内存纪律与本包一致。
 *
 * 为什么记账单元是 extent 而不是簇：
 *   40/70 现有的生命周期单位就是**连续区间**（元数据对象 = 起始簇 + 簇数；文件数据游程同理）。
 *   按簇记账会把一个 128 簇对象拆成 128 条，表大小与 I/O 都按簇数放大，而回收决策从来
 *   不需要簇粒度（要么整段可回收，要么整段不可）。
 *
 * 语义（与 docs/COW-REFCOUNT-PROPOSAL-2026-12-15.md 一致）：
 *   · 键 = (first, clusters)；extent 之间**不重叠**（相邻允许）。
 *   · refs = 指向该 extent 的**入边**条数：根槽（活动总账根 / 快照条目根 / 子卷条目根）一条，
 *     父对象指针一条；同一条边不能重复 retain。
 *   · retain：存在则 refs+1（clusters 必须一致）；不存在则插入 refs=1。
 *   · release：refs-1；归 0 时**留在表里**（状态 0 = 僵尸项，待回收），由调用方在提交点之后
 *     释放簇并调 reap 删除。对不存在项/僵尸项 release ⇒ UNDERFLOW（抓双释放）。
 *     僵尸项不能被再次 retain（必须先 reap）⇒ ZERO（抓"释放后又被引用"）。
 *   · 事务：把一组 retain/release 的 undo 记下来；提交失败可整体回滚（与 `edit_commit`
 *     的"全做或全不做"同形）。★ release 到 0 只表示"提交成功后可以回收"，**不能在提交前
 *     释放簇**——提交失败回滚后仍有人引用。
 *
 * 内存纪律：本文件**零动态分配**（40 的 INV-2）。entries 由调用方给；要扩容就走
 * `stfs_meta_refc_rehome()`（调用方给新缓冲，本函数把条目搬过去，全有或全无）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"

/* ==========================================================================
 * 1. 内部工具
 * ========================================================================== */

static stfs_meta_refc_rc_t refc_extent_ok(const stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                          uint32_t clusters)
{
    uint64_t end;

    if (clusters == 0u) {
        return STFS_META_REFC_INVALID;
    }
    end = (uint64_t)first + (uint64_t)clusters;
    if (end < (uint64_t)first) {
        return STFS_META_REFC_INVALID;            /* 首簇 + 簇数溢出：不是合法 extent */
    }
    if (t->cluster_capacity != 0u && end > t->cluster_capacity) {
        return STFS_META_REFC_OUT_OF_RANGE;        /* 越界：报一个不存在的簇号没有意义 */
    }
    return STFS_META_REFC_OK;
}

/** 第一个 first >= key 的位置。*out_found = 1 表示该位置正好 first == key。 */
static uint32_t refc_lower_bound(const stfs_meta_refc_table_t *t, stfs_cluster_t key,
                                 uint32_t *out_found)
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

/*
 * 数组内搬移（**不用 memmove**）：40 的 UEFI 分支是 freestanding，目标那头没有
 * <string.h> 的 memmove 声明（memset 由编译器内建、memmove 不是）。方向敏感，
 * 所以按"从哪端开始搬"写成两份，语义与 memmove 在本用途上一致（源与目标区间重叠）。
 */
static void refc_shift_right(stfs_meta_refc_entry_t *a, uint32_t from, uint32_t count)
{
    uint32_t i;

    for (i = count; i > from; i--) {
        a[i] = a[i - 1u];
    }
}

static void refc_shift_left(stfs_meta_refc_entry_t *a, uint32_t from, uint32_t count)
{
    uint32_t i;

    for (i = from; i + 1u < count; i++) {
        a[i] = a[i + 1u];
    }
}

/* ==========================================================================
 * 2. 初始化 / 重建 / 扩容
 * ========================================================================== */

stfs_meta_refc_rc_t stfs_meta_refc_init(stfs_meta_refc_table_t *t, stfs_meta_refc_entry_t *entries,
                                        uint32_t capacity, uint64_t cluster_capacity)
{
    if (t == NULL || entries == NULL || capacity == 0u) {
        return STFS_META_REFC_INVALID;
    }
    memset(t, 0, sizeof(*t));
    t->entries = entries;
    t->capacity = capacity;
    t->cluster_capacity = cluster_capacity;
    return STFS_META_REFC_OK;
}

void stfs_meta_refc_reset(stfs_meta_refc_table_t *t)
{
    if (t == NULL) {
        return;
    }
    t->count = 0u;
    t->n_retain = 0u;
    t->n_release = 0u;
    t->n_reap = 0u;
    t->n_underflow = 0u;
    t->dirty = 0u;
}

/*
 * 动态扩展（人类 2026-12-15 裁定 Q3：允许破"零分配"惯例做容量扩展）。
 *
 * 为什么扩容入口做成"调用方给新缓冲"而不是本层自己 realloc：
 *   40 是 freestanding（B0/UEFI 复用同一份源码），**没有**分配器可用；把扩容留在调用方
 *   既能保住 UEFI 分支（它就是给不出内存 ⇒ 如实拒绝），又让"谁把内存放大"这件事可见。
 * 全有或全无：新容量装不下现有条目 ⇒ 一个条目都不搬、表原样不动（不许半途失败）。
 */
stfs_meta_refc_rc_t stfs_meta_refc_rehome(stfs_meta_refc_table_t *t, stfs_meta_refc_entry_t *entries,
                                          uint32_t capacity)
{
    if (t == NULL || t->entries == NULL) {
        return STFS_META_REFC_INVALID;
    }
    if (entries == NULL || capacity == 0u) {
        return STFS_META_REFC_INVALID;
    }
    if (capacity < t->count) {
        return STFS_META_REFC_NO_SPACE;            /* 装不下现状：拒绝，不搬半张表 */
    }
    if (entries != t->entries && t->count != 0u) {
        uint32_t i;

        for (i = 0u; i < t->count; i++) {          /* 表按 first 升序：逐条搬，不依赖 libc */
            entries[i] = t->entries[i];
        }
    }
    t->entries = entries;
    t->capacity = capacity;
    return STFS_META_REFC_OK;
}
/* ==========================================================================
 * 3. 计数操作
 * ========================================================================== */

stfs_meta_refc_rc_t stfs_meta_refc_retain(stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                          uint32_t clusters)
{
    stfs_meta_refc_rc_t rc;
    uint32_t pos;
    uint32_t found = 0u;

    if (t == NULL || t->entries == NULL) {
        return STFS_META_REFC_INVALID;
    }
    rc = refc_extent_ok(t, first, clusters);
    if (rc != STFS_META_REFC_OK) {
        return rc;
    }
    pos = refc_lower_bound(t, first, &found);
    if (found != 0u) {
        stfs_meta_refc_entry_t *e = &t->entries[pos];

        if (e->clusters != clusters) {
            return STFS_META_REFC_RANGE;           /* 同首簇、不同长度：键冲突（两个权威） */
        }
        if (e->refs == 0u) {
            return STFS_META_REFC_ZERO;            /* 僵尸项：先 reap 再重新分配 */
        }
        if (e->refs == UINT32_MAX) {
            return STFS_META_REFC_OVERFLOW;
        }
        e->refs += 1u;
        t->n_retain += 1u;
        t->dirty = 1u;
        return STFS_META_REFC_OK;
    }
    if (t->count >= t->capacity) {
        return STFS_META_REFC_NO_SPACE;            /* 容量不足：调用方走 rehome 扩容 */
    }
    /*
     * 不重叠：前一项的尾 <= 新首；新尾 <= 后一项的首（**相邻允许**）。
     * 为什么严查：两个 extent 重叠意味着同一簇有两个"记账单元"，那么"refs 归 0 才回收"
     * 会对同一段簇给出两个互相矛盾的答案——那正是双释放/提前释放的温床。
     */
    if (pos > 0u) {
        const stfs_meta_refc_entry_t *p = &t->entries[pos - 1u];

        if ((uint64_t)p->first + (uint64_t)p->clusters > (uint64_t)first) {
            return STFS_META_REFC_OVERLAP;
        }
    }
    if (pos < t->count) {
        if ((uint64_t)first + (uint64_t)clusters > (uint64_t)t->entries[pos].first) {
            return STFS_META_REFC_OVERLAP;
        }
    }
    if (pos < t->count) {
        refc_shift_right(t->entries, pos, t->count);   /* 给新条目腾位置（表按 first 有序） */
    }
    t->entries[pos].first = first;
    t->entries[pos].clusters = clusters;
    t->entries[pos].refs = 1u;
    t->count += 1u;
    t->n_retain += 1u;
    t->dirty = 1u;
    return STFS_META_REFC_OK;
}

stfs_meta_refc_rc_t stfs_meta_refc_release(stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                           uint32_t clusters, uint32_t *out_refs)
{
    uint32_t pos;
    uint32_t found = 0u;
    stfs_meta_refc_entry_t *e;
    stfs_meta_refc_rc_t rc;

    if (t == NULL || t->entries == NULL) {
        return STFS_META_REFC_INVALID;
    }
    rc = refc_extent_ok(t, first, clusters);
    if (rc != STFS_META_REFC_OK) {
        return rc;
    }
    pos = refc_lower_bound(t, first, &found);
    if (found == 0u) {
        t->n_underflow += 1u;
        return STFS_META_REFC_UNDERFLOW;           /* 释放从未 retain 的 extent */
    }
    e = &t->entries[pos];
    if (e->clusters != clusters) {
        return STFS_META_REFC_RANGE;
    }
    if (e->refs == 0u) {
        t->n_underflow += 1u;
        return STFS_META_REFC_UNDERFLOW;           /* 重复释放 */
    }
    e->refs -= 1u;
    t->n_release += 1u;
    t->dirty = 1u;
    if (out_refs != NULL) {
        *out_refs = e->refs;
    }
    return STFS_META_REFC_OK;
}

/*
 * 装载专用：按盘上存的**总数**直接建立一条（refs 可以为 0 —— 盘上可能留着僵尸项）。
 * 为什么不做成"retain N 次"：那会把 O(1) 装载变成 O(refs)，而 refs 是任意大的；
 * 且 retain 拒绝僵尸项（那是运行期语义），装载期要照盘上原样恢复。
 */
stfs_meta_refc_rc_t stfs_meta_refc_load_entry(stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                             uint32_t clusters, uint32_t refs)
{
    stfs_meta_refc_rc_t rc;
    uint32_t pos;
    uint32_t found = 0u;

    if (t == NULL || t->entries == NULL) {
        return STFS_META_REFC_INVALID;
    }
    rc = refc_extent_ok(t, first, clusters);
    if (rc != STFS_META_REFC_OK) {
        return rc;
    }
    pos = refc_lower_bound(t, first, &found);
    if (found != 0u) {
        if (t->entries[pos].clusters != clusters) {
            return STFS_META_REFC_RANGE;
        }
        t->entries[pos].refs = refs;
        t->dirty = 1u;
        return STFS_META_REFC_OK;
    }
    if (t->count >= t->capacity) {
        return STFS_META_REFC_NO_SPACE;
    }
    if (pos > 0u) {
        const stfs_meta_refc_entry_t *p = &t->entries[pos - 1u];

        if ((uint64_t)p->first + (uint64_t)p->clusters > (uint64_t)first) {
            return STFS_META_REFC_OVERLAP;
        }
    }
    if (pos < t->count) {
        if ((uint64_t)first + (uint64_t)clusters > (uint64_t)t->entries[pos].first) {
            return STFS_META_REFC_OVERLAP;
        }
        refc_shift_right(t->entries, pos, t->count);
    }
    t->entries[pos].first = first;
    t->entries[pos].clusters = clusters;
    t->entries[pos].refs = refs;
    t->count += 1u;
    t->dirty = 1u;
    return STFS_META_REFC_OK;
}
stfs_meta_refc_rc_t stfs_meta_refc_reap(stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                        uint32_t clusters)
{
    uint32_t pos;
    uint32_t found = 0u;
    stfs_meta_refc_rc_t rc;

    if (t == NULL || t->entries == NULL) {
        return STFS_META_REFC_INVALID;
    }
    rc = refc_extent_ok(t, first, clusters);
    if (rc != STFS_META_REFC_OK) {
        return rc;
    }
    pos = refc_lower_bound(t, first, &found);
    if (found == 0u) {
        return STFS_META_REFC_NOT_FOUND;
    }
    if (t->entries[pos].clusters != clusters) {
        return STFS_META_REFC_RANGE;
    }
    if (t->entries[pos].refs != 0u) {
        return STFS_META_REFC_RANGE;               /* 还有人引用：不许删条目 */
    }
    if (pos + 1u < t->count) {
        refc_shift_left(t->entries, pos, t->count);    /* 删掉僵尸项 */
    }
    t->count -= 1u;
    t->n_reap += 1u;
    t->dirty = 1u;
    return STFS_META_REFC_OK;
}

stfs_meta_refc_rc_t stfs_meta_refc_query(const stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                         uint32_t clusters, uint32_t *out_refs)
{
    uint32_t pos;
    uint32_t found = 0u;
    stfs_meta_refc_rc_t rc;

    if (t == NULL || t->entries == NULL || out_refs == NULL) {
        return STFS_META_REFC_INVALID;
    }
    rc = refc_extent_ok(t, first, clusters);
    if (rc != STFS_META_REFC_OK) {
        return rc;
    }
    pos = refc_lower_bound(t, first, &found);
    if (found == 0u) {
        return STFS_META_REFC_NOT_FOUND;
    }
    if (t->entries[pos].clusters != clusters) {
        return STFS_META_REFC_RANGE;
    }
    *out_refs = t->entries[pos].refs;
    return STFS_META_REFC_OK;
}

/* 不变量自检：有序、不重叠、簇数>0、在卷上界内（挂载重建后与提交前各跑一次）。 */
stfs_meta_refc_rc_t stfs_meta_refc_check(const stfs_meta_refc_table_t *t)
{
    uint32_t i;

    if (t == NULL || (t->capacity != 0u && t->entries == NULL)) {
        return STFS_META_REFC_INVALID;
    }
    if (t->count > t->capacity) {
        return STFS_META_REFC_INVALID;
    }
    for (i = 0u; i < t->count; i++) {
        const stfs_meta_refc_entry_t *e = &t->entries[i];
        stfs_meta_refc_rc_t rc = refc_extent_ok(t, e->first, e->clusters);

        if (rc != STFS_META_REFC_OK) {
            return rc;
        }
        if (i > 0u) {
            const stfs_meta_refc_entry_t *p = &t->entries[i - 1u];

            if ((uint64_t)p->first + (uint64_t)p->clusters > (uint64_t)e->first) {
                return STFS_META_REFC_OVERLAP;
            }
        }
    }
    return STFS_META_REFC_OK;
}

uint32_t stfs_meta_refc_live_count(const stfs_meta_refc_table_t *t)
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

uint64_t stfs_meta_refc_live_clusters(const stfs_meta_refc_table_t *t)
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

stfs_meta_refc_rc_t stfs_meta_refc_rebuild(stfs_meta_refc_table_t *t, const stfs_meta_refc_edge_t *edges,
                                           uint32_t n_edges)
{
    uint32_t i;
    stfs_meta_refc_rc_t rc;

    if (t == NULL || (n_edges != 0u && edges == NULL)) {
        return STFS_META_REFC_INVALID;
    }
    stfs_meta_refc_reset(t);
    for (i = 0u; i < n_edges; i++) {
        rc = stfs_meta_refc_retain(t, edges[i].first, edges[i].clusters);
        if (rc != STFS_META_REFC_OK) {
            return rc;
        }
    }
    t->dirty = 0u;                                 /* 重建出来的表与盘上一致：无脏 */
    return STFS_META_REFC_OK;
}
/* ==========================================================================
 * 4. 事务（undo 日志）
 * ==========================================================================
 *
 * 为什么要有事务：`edit_commit` 是"全做或全不做"——阶段 C 写对象、阶段 D 落提交点，
 * 任何一步失败都要把计数改回原样（否则失败一次就永久偏一次：偏高=泄漏，偏低=提前释放）。
 * release 到 0 只表示"提交成功后可以回收"，**簇的释放与 reap 一律在提交点之后**。
 * ========================================================================== */

stfs_meta_refc_rc_t stfs_meta_refc_txn_begin(stfs_meta_refc_txn_t *tx, stfs_meta_refc_table_t *t)
{
    if (tx == NULL || t == NULL || t->entries == NULL) {
        return STFS_META_REFC_INVALID;
    }
    if (tx->active != 0u) {
        return STFS_META_REFC_TXN;                 /* 不支持嵌套：一个调用方一个事务 */
    }
    memset(tx, 0, sizeof(*tx));
    tx->table = t;
    tx->active = 1u;
    return STFS_META_REFC_OK;
}

/** 记下某 extent 的"改动前状态"（undo 记录）。 */
static stfs_meta_refc_rc_t refc_txn_record(stfs_meta_refc_txn_t *tx, stfs_cluster_t first,
                                           uint32_t clusters)
{
    stfs_meta_refc_table_t *t = tx->table;
    stfs_meta_refc_txn_op_t *op;
    uint32_t pos;
    uint32_t found = 0u;

    if (tx->op_count >= STFS_META_REFC_TXN_MAX_OPS) {
        return STFS_META_REFC_TXN;                 /* undo 写满：拒绝，不冒险 */
    }
    pos = refc_lower_bound(t, first, &found);
    op = &tx->ops[tx->op_count];
    op->first = first;
    op->clusters = clusters;
    if (found != 0u) {
        if (t->entries[pos].clusters != clusters) {
            return STFS_META_REFC_RANGE;
        }
        op->old_exists = 1u;
        op->old_refs = t->entries[pos].refs;
    } else {
        op->old_exists = 0u;
        op->old_refs = 0u;
    }
    tx->op_count += 1u;
    return STFS_META_REFC_OK;
}

stfs_meta_refc_rc_t stfs_meta_refc_txn_retain(stfs_meta_refc_txn_t *tx, stfs_cluster_t first,
                                              uint32_t clusters)
{
    stfs_meta_refc_rc_t rc;

    if (tx == NULL || tx->active == 0u || tx->table == NULL) {
        return STFS_META_REFC_TXN;
    }
    rc = refc_txn_record(tx, first, clusters);
    if (rc != STFS_META_REFC_OK) {
        return rc;
    }
    return stfs_meta_refc_retain(tx->table, first, clusters);
}

stfs_meta_refc_rc_t stfs_meta_refc_txn_release(stfs_meta_refc_txn_t *tx, stfs_cluster_t first,
                                               uint32_t clusters, uint32_t *out_refs)
{
    stfs_meta_refc_rc_t rc;

    if (tx == NULL || tx->active == 0u || tx->table == NULL) {
        return STFS_META_REFC_TXN;
    }
    rc = refc_txn_record(tx, first, clusters);
    if (rc != STFS_META_REFC_OK) {
        return rc;
    }
    return stfs_meta_refc_release(tx->table, first, clusters, out_refs);
}

stfs_meta_refc_rc_t stfs_meta_refc_txn_commit(stfs_meta_refc_txn_t *tx)
{
    if (tx == NULL || tx->active == 0u) {
        return STFS_META_REFC_TXN;
    }
    tx->op_count = 0u;
    tx->active = 0u;
    return STFS_META_REFC_OK;
}

stfs_meta_refc_rc_t stfs_meta_refc_txn_rollback(stfs_meta_refc_txn_t *tx)
{
    stfs_meta_refc_table_t *t;
    uint32_t i;

    if (tx == NULL || tx->active == 0u || tx->table == NULL) {
        return STFS_META_REFC_TXN;
    }
    t = tx->table;
    for (i = tx->op_count; i > 0u; i--) {
        const stfs_meta_refc_txn_op_t *op = &tx->ops[i - 1u];
        uint32_t pos;
        uint32_t found = 0u;

        pos = refc_lower_bound(t, op->first, &found);
        if (found == 0u) {
            return STFS_META_REFC_TXN;             /* undo 找不到条目：表被外部改过，报错不猜 */
        }
        if (t->entries[pos].clusters != op->clusters) {
            return STFS_META_REFC_TXN;
        }
        if (op->old_exists != 0u) {
            t->entries[pos].refs = op->old_refs;
        } else {
            if (pos + 1u < t->count) {
                refc_shift_left(t->entries, pos, t->count);   /* undo"新增条目"：删掉它 */
            }
            t->count -= 1u;
        }
    }
    tx->op_count = 0u;
    tx->active = 0u;
    t->dirty = 1u;
    return STFS_META_REFC_OK;
}
