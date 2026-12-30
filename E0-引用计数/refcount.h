/*
 * refcount.h — StFS 独立原型 E0：extent 引用计数表（纯数据结构，不接主链）
 * ============================================================================
 *
 * 这是什么（以及不是什么）：
 *   - 这是 F1.1b（COW 克隆 + 引用计数）提案的**可执行原型**：一个按"分配单元
 *     （extent = first_cluster + clusters）"记账、计数"入边引用条数"的索引表。
 *   - **不落盘、不改任何盘上格式、不接 40/70/05**：表完全由调用方给内存；盘上真值
 *     仍是 40 的元数据对象图（根 = 活动总账根 + 快照条目根 + 子卷条目根）。
 *   - 本原型只证明"数据结构 + 判据语义"可行且能被变异测试抓红；不等于主链接线。
 *
 * 语义（与 docs/COW-REFCOUNT-PROPOSAL-2026-12-15.md 一致）：
 *   · 键 = (first, clusters)，extent 之间**不重叠**（相邻允许）。
 *   · refs = 指向该 extent 的**入边**条数：根槽（活动根/快照/子卷）一条，
 *     父对象指针一条；同一条边不能重复 retain。
 *   · retain：存在则 refs+1（clusters 必须一致）；不存在则插入 refs=1。
 *   · release：refs-1；归 0 时**留在表里**（状态 0 = 待回收），由调用方在
 *     提交点之后释放簇并调 reap 删除。重复 release / 释放不存在项 ⇒ UNDERFLOW（抓双释放）。
 *     refs=0 的僵尸项不能被再次 retain（必须先 reap）⇒ 抓"释放后又被引用"。
 *   · 事务：把一组 retain/release 的 undo 记下来；提交失败可整体回滚（与 40 的
 *     edit 提交"全做或全不做"同形）。注意：release 到 0 只表示"提交成功后可以回收"，
 *     **不能在提交前释放簇**（提交失败回滚后仍有人引用）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_E0_REFCOUNT_H
#define STFS_E0_REFCOUNT_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t refc_status_t;

#define REFC_OK               0
#define REFC_ERR_BADARG      (-1)  /* 入参非法（空表、clusters==0、溢出等） */
#define REFC_ERR_NOSPACE     (-2)  /* 表容量/调用方内存不足 */
#define REFC_ERR_UNDERFLOW   (-3)  /* 释放不存在/已归零项：双释放信号 */
#define REFC_ERR_NOTFOUND    (-4)  /* 查/ reap 的 extent 不在表里 */
#define REFC_ERR_OVERLAP     (-5)  /* 新 extent 与已有 extent 重叠（两个权威） */
#define REFC_ERR_RANGE       (-6)  /* 越界或同一 first 的 clusters 不一致 */
#define REFC_ERR_OVERFLOW    (-7)  /* refs 计数饱和 */
#define REFC_ERR_TXN         (-8)  /* 事务状态/undo 容量错误 */
#define REFC_ERR_ZERO        (-9)  /* 对 refs==0 的僵尸项再 retain（须先 reap） */

#define REFC_TXN_MAX_OPS 64u

/** 一条 extent 的计数条目。按 first 排序存放在调用方数组里。 */
typedef struct refc_entry {
    uint64_t first;     /* 首簇号（簇号 0 合法；clusters>0） */
    uint32_t clusters;  /* 簇数（>0） */
    uint32_t refs;      /* 入边引用条数；0 = 已归零、待 reap */
} refc_entry_t;

/** 引用计数表（零动态分配：entries 由调用方给）。 */
typedef struct refc_table {
    refc_entry_t *entries;     /* 调用方内存，按 first 升序 */
    uint32_t      capacity;
    uint32_t      count;
    uint64_t      cluster_capacity; /* 卷簇数上界；0 = 不检查（原型/测试用） */
    /* 观测计数（累计） */
    uint64_t      n_retain;
    uint64_t      n_release;
    uint64_t      n_reap;
    uint64_t      n_underflow;
} refc_table_t;

/** 事务 undo 记录：一次 retain/release 之前的条目状态。 */
typedef struct refc_txn_op {
    uint64_t first;
    uint32_t clusters;
    uint32_t old_refs;
    uint8_t  old_exists;
} refc_txn_op_t;

typedef struct refc_txn {
    refc_table_t  *table;
    refc_txn_op_t  ops[REFC_TXN_MAX_OPS];
    uint32_t       op_count;
    uint32_t       active;
} refc_txn_t;

/** 从盘上对象图重建时的一条入边记录（owner 仅诊断用：边从哪来）。 */
typedef struct refc_edge {
    uint64_t owner;
    uint64_t first;
    uint32_t clusters;
} refc_edge_t;

/**
 * 初始化表。entries 由调用方提供 capacity 个元素；cluster_capacity=0 不查上界。
 * 重复 init 会清零计数。
 */
refc_status_t refc_init(refc_table_t *t, refc_entry_t *entries, uint32_t capacity,
                        uint64_t cluster_capacity);

/** 清空全部条目与统计（保留配置），用于挂载期重建。 */
void refc_reset(refc_table_t *t);

/** 加一条引用（extent 不存在则新建 refs=1）。 */
refc_status_t refc_retain(refc_table_t *t, uint64_t first, uint32_t clusters);

/**
 * 减一条引用。out_refs 可空：写回递减后的 refs（0 表示"提交成功后可由调用方释放"）。
 * 项不存在、clusters 不符、refs 已是 0 ⇒ 错误（不静默）。
 */
refc_status_t refc_release(refc_table_t *t, uint64_t first, uint32_t clusters,
                           uint32_t *out_refs);

/** 释放簇之后删除已归零的条目（只允许删 refs==0 的项）。 */
refc_status_t refc_reap(refc_table_t *t, uint64_t first, uint32_t clusters);

/** 查当前 refs（僵尸项返回 0）；不存在/不符返回错误。 */
refc_status_t refc_query(const refc_table_t *t, uint64_t first, uint32_t clusters,
                         uint32_t *out_refs);

/** 不变量自检：有序、不重叠、簇数>0、在卷上界内。 */
refc_status_t refc_check(const refc_table_t *t);

/** 当前活条目数（refs>0）与这些条目覆盖的簇数（诊断/判据读数用）。 */
uint32_t refc_live_count(const refc_table_t *t);
uint64_t refc_live_clusters(const refc_table_t *t);

/** 从入边列表重建（先 reset 再逐条 retain）。中途失败返回错误、表为部分状态。 */
refc_status_t refc_rebuild(refc_table_t *t, const refc_edge_t *edges, uint32_t n_edges);

/** 事务：begin → retain/release → commit 或 rollback。 */
refc_status_t refc_txn_begin(refc_txn_t *tx, refc_table_t *t);
refc_status_t refc_txn_retain(refc_txn_t *tx, uint64_t first, uint32_t clusters);
refc_status_t refc_txn_release(refc_txn_t *tx, uint64_t first, uint32_t clusters,
                               uint32_t *out_refs);
refc_status_t refc_txn_commit(refc_txn_t *tx);
refc_status_t refc_txn_rollback(refc_txn_t *tx);

#ifdef __cplusplus
}
#endif

#endif /* STFS_E0_REFCOUNT_H */
