/*
 * checkpoint.c — 开发包 50：检查点自上而下推进 / 树自洽 / 重放计时
 * ============================================================================
 *
 * 覆盖 `AC-50.8`（检查点自上而下推进 + 中断后树自洽）与 `AC-50.10`（重放计时）。
 *
 * 三条实现立场：
 *
 *   1. **层序 = 自上而下**。序列表用 BFS 建（父先于子），每格推进时重新读一遍
 *      该日志区的头记录与全部条目——因此"父的落定序号严格小于子的落定序号"
 *      是结构性的，不是靠调用方守规矩。
 *   2. **中断点只影响"这一格要不要落定"**，不影响已经落定的格。于是"任意中断点
 *      停下 → 续作到完成"之后，树必然自洽；`tree_consistent()` 给出可核结论。
 *   3. **重放不解释载荷**。本文件只读头记录与父日志条目（本包的字节），
 *      目录项载荷是 `70`/`90` 的字节，本包一个都不碰。
 *
 *   **B10 演进注（2026-10-09）**：上列第 3 条是**首批**的边界陈述，**原文一字不动**。
 *   本批**已做**的是把「重放」从**计数**升级为**解释的接线**：`stfs_journal_replay_wired()`
 *   （`journal.h` §7.1）逐条把**量表事实**（15 B 结构链接 ＋ 归属层标识 ＋ 身份，
 *   **不含任何语义猜测**）交给**归属层提供的解码器**，并分账为 `entries_explained` /
 *   `entries_unwired` / `entries_unknown`：未接线、未知语义、**懒解码**（答 `STFS_OK`
 *   却把 `applied` 留 0）**都计红**、一并以 `STFS_ERR_NOT_SUPPORTED` 收场；
 *   接线表 `struct_size` / `version` 不符 ⇒ `INVALID_ARG`（「表填错」与「没接线」
 *   是两个**都可见**的事实）。旧计时面 `stfs_journal_replay_timed()` 的 ABI 与行为
 *   **一字不动**，两面共用同一段遍历、账目同源。
 *   **仍未做**的仍是本条那句：**载荷字节的解释**——本文件依旧只读头记录与父日志条目，
 *   目录项载荷是 `70`/`90` 的字节，本包一个都不碰（语义归归属层）。
 *
 * 本文件的两个缓冲纪律（都来自实测缺陷，改动前请先读 README R-11）：
 *   · `ck_head_buf(ctx)` 是**父头记录**的工作区，条目读要逐槽拿它解析；
 *   · 需要**同时**持有"父头 + 子头"时（`tree_consistent`），子头必须读到
 *     `STFS_JOURNAL_SCRATCH_ENTRY_OFF` 那半段，**绝不**能覆盖父头。
 *
 * 只使用 `<stddef.h>` / `<stdint.h>` / `<stdbool.h>`，无宿主头。
 * 无动态分配，无运行期断言（注释中亦不出现被机械扫描的那个英文词）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* ⚠️ 不要在这里直接 include <stddef.h>/<stdint.h>（2026-11-12，T20 内核档实测）：
 *   `journal.h` → `stfs.h` 在 `__KERNEL__` 档取 `<linux/types.h>`，而内核把 `uint64_t` 定义成
 *   `u64`(long long)；若本文件先 include gcc 的 `<stdint.h>`（`uint64_t` = long）⇒
 *   `linux/types.h:113: conflicting types for uint64_t`。
 *   ⇒ 类型统一由 `journal.h` 带进来（它已经做了唯一一处分派）。
 *   判据：本文件 grep `<stdint.h>` 必须为 0；内核档由 T20 真编验。 */

#include "journal.h"

/* ==========================================================================
 * 0. 固定容量状态表（按上下文指针索引；无动态分配）
 * ========================================================================== */

#define CK_SLOTS 4u

typedef struct ck_node {
    stfs_cluster_t cluster;
    uint32_t       depth;
    uint32_t       folder_id;
    uint32_t       parent_seq;
    uint32_t       entry_count;
} ck_node_t;

typedef struct ck_state {
    const stfs_journal_context_t *key;
    uint32_t in_use;
    uint32_t built;
    uint32_t cursor;
    uint32_t interrupt_at;
    uint32_t step_count;
    uint32_t entry_total;
    /*
     * 1 = 层序表**没建全**：日志树里的日志区数超过了 `STFS_JOURNAL_CHECKPOINT_STEP_MAX`
     * （固定容量，无动态分配），多出来的子区被**丢掉**了。
     *
     * 为什么必须有这一位：丢掉之后，`ck_replay_core()` 照样把已枚举的那部分走完、
     * 照样 `tree_ok == 1`、照样返回 `STFS_OK` —— 那正是"修复不完整却报绿"的形态。
     * 容量上限是**实现事实**，不是"这棵树没问题"；两者必须能被区分（纪律三：不静默）。
     */
    uint32_t truncated;
    ck_node_t nodes[STFS_JOURNAL_CHECKPOINT_STEP_MAX];
} ck_state_t;

static ck_state_t g_ck[CK_SLOTS];

static void ck_zero(void *ptr, size_t n)
{
    uint8_t *p = (uint8_t *)ptr;
    size_t i;

    for (i = 0u; i < n; i++) {
        p[i] = 0u;
    }
}

/**
 * 该地址上此刻是否真有一个**打开着的**日志上下文。
 *
 * 存在的理由：状态表按 `ctx` 指针索引，而测试与装配层都用栈上的
 * `stfs_journal_context_t`——前一个卷 release、新卷 memset 之后，
 * **同一栈地址会被复用**。只比指针会把上一个卷的层序表当成新卷的
 * （跨用例状态泄漏：新卷"凭空"有 4 格、区域表"凭空"已登记）。
 * `stfs_journal_close()` 会把 `magic` 清零，故"指针相同但 magic 不符"
 * 恰好是"这个地址已经被别人用了"的可判据形态。
 */
static int ck_ctx_live(const stfs_journal_context_t *ctx)
{
    const stfs_st_context_t *st;

    if (ctx == NULL || ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN ||
        ctx->storage_handle == STFS_HANDLE_INVALID) {
        return 0;
    }
    /* 挂靠的存储上下文已关闭（或 _ex 字节副本的原上下文已释放）⇒ 不是活上下文。 */
    st = (const stfs_st_context_t *)(uintptr_t)ctx->storage_handle;
    return (st->magic == STFS_ST_CONTEXT_MAGIC) ? 1 : 0;
}

/* 该槽的 key 是否仍是一个**自己持有**该槽的活上下文（可保留其槽位）。
 * _ex 字节副本/已释放内存的旧 key 的 storage_handle 不指向自己的 storage ⇒ 不占槽。 */
static int ck_ctx_owns_slot(const stfs_journal_context_t *ctx)
{
    const stfs_st_context_t *st;

    if (ctx == NULL || ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return 0;
    }
    if (ctx->storage_handle != (stfs_handle_t)(uintptr_t)&ctx->storage) {
        return 0;
    }
    st = (const stfs_st_context_t *)(uintptr_t)ctx->storage_handle;
    return (st->magic == STFS_ST_CONTEXT_MAGIC) ? 1 : 0;
}

static ck_state_t *ck_lookup(const stfs_journal_context_t *ctx, int create)
{
    ck_state_t *spare = NULL;
    uint32_t i;

    for (i = 0u; i < CK_SLOTS; i++) {
        if (g_ck[i].in_use != 0u && g_ck[i].key == ctx) {
            if (ck_ctx_live(ctx) != 0) {
                return &g_ck[i];
            }
            /*
             * 同一地址但上下文已关闭：旧登记作废，允许该槽被重新征用。
             * 不作废的话，新卷（同栈地址）会读到上一个卷的层序表。
             */
            ck_zero(&g_ck[i], sizeof(g_ck[i]));
            if (spare == NULL) {
                spare = &g_ck[i];
            }
            continue;
        }
        if (g_ck[i].in_use != 0u) {
            if (ck_ctx_owns_slot(g_ck[i].key) == 0 && spare == NULL) {
                spare = &g_ck[i]; /* 原上下文已关闭/非自有副本 ⇒ 首选回收 */
            }
        } else if (spare == NULL) {
            spare = &g_ck[i];
        }
    }
    if (create == 0) {
        return NULL;
    }
    if (spare == NULL) {
        return NULL; /* 4 槽全在用：拒绝新上下文，绝不覆盖别人的状态 */
    }
    ck_zero(spare, sizeof(*spare));
    spare->key = ctx;
    spare->in_use = 1u;
    spare->interrupt_at = STFS_JOURNAL_NO_INTERRUPT;
    return spare;
}

static stfs_status_t ck_ctx_usable(const stfs_journal_context_t *ctx)
{
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->scratch == NULL ||
        ctx->scratch_bytes < STFS_JOURNAL_SCRATCH_BYTES(ctx->payload_bytes)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    return STFS_OK;
}

static uint8_t *ck_head_buf(stfs_journal_context_t *ctx)
{
    return ctx->scratch + STFS_JOURNAL_SCRATCH_HEAD_OFF;
}

static stfs_status_t ck_read_head(stfs_journal_context_t *ctx, stfs_cluster_t cluster,
                                  stfs_journal_head_prefix_t *out)
{
    return stfs_journal_head_read(ctx, cluster, ck_head_buf(ctx), ctx->payload_bytes, out);
}

static int ck_root_ok(const stfs_journal_context_t *ctx)
{
    return (ctx->root_cluster != 0u) &&
           (ctx->root_cluster != (stfs_cluster_t)STFS_ST_CLUSTER_NONE);
}

/* ==========================================================================
 * 1. 层序表（BFS：父先于子）
 * ========================================================================== */

static int ck_seen(const ck_state_t *st, stfs_cluster_t cluster)
{
    uint32_t i;

    for (i = 0u; i < st->step_count; i++) {
        if (st->nodes[i].cluster == cluster) {
            return 1;
        }
    }
    return 0;
}

static stfs_status_t ck_build(stfs_journal_context_t *ctx, ck_state_t *st)
{
    stfs_cluster_t queue[STFS_JOURNAL_CHECKPOINT_STEP_MAX];
    uint32_t qdepth[STFS_JOURNAL_CHECKPOINT_STEP_MAX];
    uint32_t qparent[STFS_JOURNAL_CHECKPOINT_STEP_MAX];
    uint32_t qh = 0u;
    uint32_t qt = 0u;
    stfs_status_t rc;

    st->step_count = 0u;
    st->entry_total = 0u;
    if (ck_root_ok(ctx) == 0) {
        return STFS_ERR_RECOVERY_REQUIRED; /* 没有根就没有日志树 */
    }
    queue[0] = ctx->root_cluster;
    qdepth[0] = 0u;
    qparent[0] = STFS_JOURNAL_NO_SEQ;
    qt = 1u;

    while (qh < qt && st->step_count < STFS_JOURNAL_CHECKPOINT_STEP_MAX) {
        stfs_journal_head_prefix_t p;
        ck_node_t *node;
        uint32_t seq;
        uint32_t slot;

        rc = ck_read_head(ctx, queue[qh], &p);
        if (rc != STFS_OK) {
            return rc;
        }
        node = &st->nodes[st->step_count];
        node->cluster = queue[qh];
        node->depth = qdepth[qh];
        node->folder_id = p.folder_id;
        node->parent_seq = qparent[qh];
        node->entry_count = p.entry_count;
        seq = st->step_count;
        st->step_count += 1u;
        st->entry_total += p.entry_count;

        /*
         * 这里只读条目、**不读子头**：`ck_head_buf()` 里的父头在整个内层循环里
         * 必须保持不动（`stfs_journal_entry_read()` 的 `head` 入参就是它）。
         * 需要子头信息的场合（`tree_consistent`）另用后半段缓冲，见该函数。
         */
        for (slot = 0u; slot < p.entry_count; slot++) {
            stfs_journal_parent_entry_t e;

            rc = stfs_journal_entry_read(ctx, queue[qh], ck_head_buf(ctx),
                                         ctx->payload_bytes, slot, &e);
            if (rc != STFS_OK) {
                return rc;
            }
            if (e.state == STFS_JOURNAL_ENTRY_STATE_RECLAIM_PENDING) {
                continue; /* 子树已删：不再下探 */
            }
            if (stfs_journal_entry_is_tree_edge(e.type) == 0) {
                /*
                 * B10：载荷链接条目**不是树边**——它的 `child_cluster` 是**值槽**
                 * （旧簇号/序号/身份……由归属层定义）。顺着它下探就是把一个任意值
                 * 当子日志区簇号去读，读不回来还会被误判成"悬空引用"⇒ 假红。
                 */
                continue;
            }
            if (ck_seen(st, e.child_cluster) != 0) {
                continue; /* 已入表：去重，避免同一日志区被推两次 */
            }
            /*
             * **队列内也要去重**：`ck_seen()` 只看"已入表"的节点，而同一个子区可能在
             * 父条目区里出现多次（AC-50.10 的 120 条同目标用例就是这种形态）。
             * 不去重的话队列会被同一个簇灌满，于是"容量到顶"被**假的重复**触发，
             * 真正的树深度反而没被枚举 —— 那会让 `truncated` 变成误报（比漏报更坏：
             * 它教调用方忽略这个码）。
             */
            {
                uint32_t q;
                int dup = 0;

                for (q = 0u; q < qt; q++) {
                    if (queue[q] == e.child_cluster) {
                        dup = 1;
                        break;
                    }
                }
                if (dup != 0) {
                    continue;
                }
            }
            if (qt >= STFS_JOURNAL_CHECKPOINT_STEP_MAX) {
                /* 容量到顶：这个子区**进不了层序表**。记下来（不是静默跳过）——
                 * 调用方据此知道"这次只覆盖了一部分树"，见 `truncated` 的注释。 */
                st->truncated = 1u;
                continue;
            }
            queue[qt] = e.child_cluster;
            qdepth[qt] = node->depth + 1u;
            qparent[qt] = seq;
            qt += 1u;
        }
        qh += 1u;
    }
    /* 循环也可能因为 `step_count` 到顶而退出：那时队列里还有没展开的子区 ⇒ 同样是没建全。 */
    if (qh < qt) {
        st->truncated = 1u;
    }
    return STFS_OK;
}

static stfs_status_t ck_ensure(stfs_journal_context_t *ctx, ck_state_t *st)
{
    stfs_status_t rc;

    if (st->built != 0u) {
        return STFS_OK;
    }
    st->truncated = 0u;   /* 每次重建都从"没截断"开始：不能沿用上一棵树的事实 */
    rc = ck_build(ctx, st);
    if (rc != STFS_OK) {
        return rc;
    }
    st->built = 1u;
    return STFS_OK;
}

/* ==========================================================================
 * 2. 检查点推进（AC-50.8）
 * ========================================================================== */

stfs_status_t stfs_journal_checkpoint_begin(stfs_journal_context_t *ctx)
{
    ck_state_t *st;
    stfs_status_t rc = ck_ctx_usable(ctx);

    if (rc != STFS_OK) {
        return rc;
    }
    st = ck_lookup(ctx, 1);
    if (st == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    ck_zero(st->nodes, sizeof(st->nodes));
    st->built = 0u;
    st->cursor = 0u;
    st->step_count = 0u;
    st->entry_total = 0u;
    st->interrupt_at = STFS_JOURNAL_NO_INTERRUPT;
    return STFS_OK;
}

stfs_status_t stfs_journal_checkpoint_set_interrupt(stfs_journal_context_t *ctx,
                                                    uint32_t step_index)
{
    ck_state_t *st;
    stfs_status_t rc = ck_ctx_usable(ctx);

    if (rc != STFS_OK) {
        return rc;
    }
    if (step_index != STFS_JOURNAL_NO_INTERRUPT &&
        step_index >= STFS_JOURNAL_CHECKPOINT_STEP_MAX) {
        return STFS_ERR_INVALID_ARG;
    }
    st = ck_lookup(ctx, 1);
    if (st == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    st->interrupt_at = step_index;
    return STFS_OK;
}

stfs_status_t stfs_journal_checkpoint_step(stfs_journal_context_t *ctx,
                                           stfs_checkpoint_report_t *out)
{
    ck_state_t *st;
    stfs_journal_head_prefix_t p;
    stfs_status_t rc;
    uint32_t slot;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = ck_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    ck_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->parent_seq = STFS_JOURNAL_NO_SEQ;

    st = ck_lookup(ctx, 1);
    if (st == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    rc = ck_ensure(ctx, st);
    if (rc != STFS_OK) {
        return rc;
    }
    out->steps_total = st->step_count;
    out->entries_total = st->entry_total;

    if (st->cursor >= st->step_count) {
        out->seq = st->cursor;
        out->finished = 1u;
        /*
         * ★2026-12-03（人类裁定"翻新按最干净的那个"）：**翻新只在检查点完成的这一刻尝试**。
         *   理由：翻新的合法前提就是"所有条目已提交且已被检查点越过"，而"检查点报 finished"
         *   是这个状态成立的**唯一确定信号**——不需要额外水位阈值、不需要定时器、不需要调参。
         *   函数自己是幂等的（不满则不写盘），所以这里不必先判满。
         *   失败**不影响检查点本身的成功**（只读挂载时必然返回 READ_ONLY，属正常）：
         *   翻新是维护动作，不能把它变成检查点的前置条件。
         */
        (void)stfs_journal_head_roll_generation(ctx, ctx->root_cluster, NULL);
        return STFS_OK;
    }
    if (st->interrupt_at == st->cursor) {
        /* 本格**不落定**：游标不前进，续作时会重新执行这一格。 */
        out->seq = st->cursor;
        out->interrupted = 1u;
        return STFS_ERR_INTERRUPTED;
    }

    rc = ck_read_head(ctx, st->nodes[st->cursor].cluster, &p);
    if (rc != STFS_OK) {
        return rc;
    }
    for (slot = 0u; slot < p.entry_count; slot++) {
        stfs_journal_parent_entry_t e;

        rc = stfs_journal_entry_read(ctx, st->nodes[st->cursor].cluster, ck_head_buf(ctx),
                                     ctx->payload_bytes, slot, &e);
        if (rc != STFS_OK) {
            return rc;
        }
    }

    out->seq = st->cursor;
    out->layer = p.layer;
    out->folder_id = p.folder_id;
    out->depth = st->nodes[st->cursor].depth;
    out->parent_seq = st->nodes[st->cursor].parent_seq;
    out->log_cluster = st->nodes[st->cursor].cluster;
    out->entries_affected = p.entry_count;
    out->generation = p.generation;

    st->cursor += 1u;
    if (st->cursor >= st->step_count) {
        out->finished = 1u;
        /* 同上：完成点尝试翻新；幂等，不满不写盘；失败不改变检查点结果。 */
        (void)stfs_journal_head_roll_generation(ctx, ctx->root_cluster, NULL);
    }
    return STFS_OK;
}

/* ==========================================================================
 * 3. 树自洽（无悬空 / 无环 / 世代不倒退）
 * ========================================================================== */

stfs_status_t stfs_journal_tree_consistent(stfs_journal_context_t *ctx,
                                           stfs_tree_report_t *out)
{
    stfs_cluster_t queue[STFS_JOURNAL_TREE_VISIT_MAX];
    uint64_t parent_gen[STFS_JOURNAL_TREE_VISIT_MAX];
    uint32_t qh = 0u;
    uint32_t qt = 0u;
    uint32_t visited = 0u;
    uint8_t *child_head;
    stfs_status_t rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = ck_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    ck_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->bad_cluster = STFS_JOURNAL_NO_CLUSTER;

    if (ck_root_ok(ctx) == 0) {
        out->consistent = 0u;
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    /*
     * 子头记录必须读到**另一个**缓冲。
     *
     * `ck_head_buf()` 里放的是父头记录，而 `stfs_journal_entry_read()` 的
     * `head` 入参要求"本层父头"——内层 for 循环里每个槽都要用它解析。
     * 若子头也读进同一缓冲，第二个槽就会拿着子头去解析父条目：解析本身会成功
     * （子头也是合法头记录），但 `slot >= 子头.entry_count` 会让 `entry_read`
     * 返回 `NOT_FOUND`，被下面的分支误判成"悬空引用"——于是**每一棵自洽的树
     * 都被报成不一致**。这是本批自查抓到的真缺陷（README R-11）。
     *
     * 后半段（溢出条目簇工作区）此刻空闲，用它放子头；即便下一次 `entry_read`
     * 走了溢出段会覆盖它，`cp` 已是解析后的结构体副本，不受影响。
     */
    child_head = ctx->scratch + STFS_JOURNAL_SCRATCH_ENTRY_OFF(ctx->payload_bytes);

    queue[0] = ctx->root_cluster;
    parent_gen[0] = 0u;
    qt = 1u;

    while (qh < qt && visited < STFS_JOURNAL_TREE_VISIT_MAX) {
        stfs_journal_head_prefix_t p;
        uint32_t slot;

        rc = ck_read_head(ctx, queue[qh], &p);
        if (rc != STFS_OK) {
            out->dangling += 1u;
            if (out->bad_cluster == STFS_JOURNAL_NO_CLUSTER) {
                out->bad_cluster = queue[qh];
            }
            qh += 1u;
            continue;
        }
        visited += 1u;
        out->nodes += 1u;
        if (out->min_generation == 0u || p.generation < out->min_generation) {
            out->min_generation = p.generation;
        }
        if (parent_gen[qh] != 0u && p.generation < parent_gen[qh]) {
            out->generation_regress += 1u; /* 世代不倒退 */
        }

        for (slot = 0u; slot < p.entry_count; slot++) {
            stfs_journal_parent_entry_t e;
            stfs_journal_head_prefix_t cp;
            uint32_t k;
            int dup = 0;

            /* 父头仍在 `ck_head_buf()` 里（子头走的是另一个缓冲）。 */
            rc = stfs_journal_entry_read(ctx, queue[qh], ck_head_buf(ctx),
                                         ctx->payload_bytes, slot, &e);
            if (rc != STFS_OK) {
                out->dangling += 1u;
                if (out->bad_cluster == STFS_JOURNAL_NO_CLUSTER) {
                    out->bad_cluster = queue[qh];
                }
                continue;
            }
            out->entry_count += 1u;
            if (stfs_journal_entry_is_tree_edge(e.type) == 0) {
                /*
                 * B10：载荷链接条目计进 `entry_count`（它确实占了一个槽、也确实是本层的
                 * 条目），但**不**计进 `links`、也**不**参与悬空判定：值槽不是簇号，
                 * 判它悬空就是凭一个非簇号造红。
                 */
                continue;
            }
            if (e.state != STFS_JOURNAL_ENTRY_STATE_NORMAL &&
                e.state != STFS_JOURNAL_ENTRY_STATE_PENDING_CHANGE) {
                continue;
            }
            out->links += 1u;
            rc = stfs_journal_head_read(ctx, e.child_cluster, child_head,
                                        ctx->payload_bytes, &cp);
            if (rc != STFS_OK) {
                out->dangling += 1u;
                if (out->bad_cluster == STFS_JOURNAL_NO_CLUSTER) {
                    out->bad_cluster = e.child_cluster;
                }
                continue;
            }
            if (cp.parent_folder_id != p.folder_id || cp.parent_slot != slot ||
                (uint32_t)e.length_clusters != cp.log_clusters) {
                out->dangling += 1u;
                if (out->bad_cluster == STFS_JOURNAL_NO_CLUSTER) {
                    out->bad_cluster = e.child_cluster;
                }
                continue;
            }
            for (k = 0u; k < qt; k++) {
                if (queue[k] == e.child_cluster) {
                    dup = 1;
                    break;
                }
            }
            if (dup != 0) {
                out->cycles += 1u;
                continue;
            }
            if (qt < STFS_JOURNAL_TREE_VISIT_MAX) {
                queue[qt] = e.child_cluster;
                parent_gen[qt] = p.generation;
                qt += 1u;
            }
        }
        qh += 1u;
    }

    out->consistent = (out->dangling == 0u && out->cycles == 0u &&
                       out->generation_regress == 0u)
                          ? 1u
                          : 0u;
    return (out->consistent != 0u) ? STFS_OK : STFS_ERR_CORRUPT;
}

/* ==========================================================================
 * 4. 重放遍历内核（**计时面与接线面共用同一段遍历**，账目同源）
 *
 * 立场：本包对一条记录的陈述止于「结构链接 ＋ 它所在日志区的归属层标识」。
 * 载荷**语义**由接线表指定的归属层解码器自述（见第 5 节与 `journal.h` §7.1），
 * 本内核只做三件事：遍历、逐条校验读取、把可读的条目原样交给解码器。
 * `wiring == NULL`（旧计时面）时内核行为与 B10 之前**一字不差**。
 * ========================================================================== */

static stfs_status_t ck_replay_core(stfs_journal_context_t *ctx,
                                    const stfs_journal_replay_wiring_t *wiring,
                                    stfs_replay_timing_t *timing,
                                    stfs_replay_report_t *report);

/* ==========================================================================
 * 5. 接线面（B10：把「重放」从计数升级为解释）
 *
 * 三条硬口径的落地位置：
 *   · 未接线（表里该层没有解码器）⇒ `entries_unwired` 计数 + 收场 `NOT_SUPPORTED`；
 *   · 解码器答「未知语义」⇒ `entries_unknown` 计数 + 收场 `NOT_SUPPORTED`（**不猜**）；
 *   · 表自述（`struct_size` ＋ `version`）不符 ⇒ `INVALID_ARG`（填错表 ≠ 没接线）。
 * 本包**不替任何归属层解释载荷**：交给解码器的是量表事实，收回的是归属层自述。
 * ========================================================================== */

/** 数据层标识是否落在本包定义的层词汇内（本包不新增跨包词汇）。 */
static int ck_layer_known(uint32_t layer)
{
    return (layer < (uint32_t)STFS_JOURNAL_LAYER_COUNT) ? 1 : 0;
}

/* 接线表的**加性尺寸下限** = 本层真的读的最后一个字段末端。
 *
 * 本层读 `struct_size` / `version` / `count`，并对 `slots[0 .. count-1]` 读
 * `kind` / `decode` / `cookie`（`count ≤ STFS_JOURNAL_REPLAY_WIRING_SLOTS`）
 * ⇒ 最远读到 `slots[SLOTS-1]` 的末字节。数组是本结构**末字段** ⇒ 今天下限
 * **等于** sizeof（与 05 的 checkpoint 一处同形：那一处的下限也正好是 sizeof）；
 * 加性因此只体现"更长照收"这一半。将来在 `slots[]` 之后追加字段时，本宏不变，
 * 旧调用方（按今天 sizeof 自述）继续被接受。
 * **不许**改回 `!= sizeof`（改了就把"调用方头比库新"判死）。 */
#define STFS_CK_WIRING_MIN_BYTES                                                \
    ((uint32_t)(offsetof(stfs_journal_replay_wiring_t, slots) +                 \
                sizeof(((stfs_journal_replay_wiring_t *)0)->slots)))

/**
 * 接线表自述校验。
 *
 * 「表填错」（调用方误用：尺寸**低于加性下限**／版本／槽位数／层标识不符）与「没接线」
 * （能力缺失：`wiring == NULL`）是**两个都可见**的事实，故分开返回。
 */
static stfs_status_t ck_wiring_check(const stfs_journal_replay_wiring_t *wiring)
{
    uint32_t i;

    if (wiring == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (wiring->struct_size < STFS_CK_WIRING_MIN_BYTES ||
        wiring->version != STFS_JOURNAL_REPLAY_WIRING_VERSION) {
        return STFS_ERR_INVALID_ARG;
    }
    if (wiring->count > (uint32_t)STFS_JOURNAL_REPLAY_WIRING_SLOTS) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < wiring->count; i++) {
        if (ck_layer_known(wiring->slots[i].kind) == 0) {
            return STFS_ERR_INVALID_ARG;
        }
    }
    return STFS_OK;
}

/**
 * 取某数据层对应的解码器格：**后一格覆盖前一格**（一层一解码器，本包不解释优先级）。
 * 该层不在表里 ⇒ `NULL`（生产面按「未接线」如实计入）。
 */
static const stfs_journal_replay_wiring_slot_t *
ck_wiring_slot(const stfs_journal_replay_wiring_t *wiring, uint32_t layer)
{
    const stfs_journal_replay_wiring_slot_t *found = NULL;
    uint32_t i;

    for (i = 0u; i < wiring->count && i < (uint32_t)STFS_JOURNAL_REPLAY_WIRING_SLOTS; i++) {
        if (wiring->slots[i].kind == layer) {
            found = &wiring->slots[i];
        }
    }
    return found;
}

/**
 * 把一条已校验通过的条目交给归属层解码器，并把**归属层自述**汇总进报告。
 *
 * `report == NULL` ⇒ 旧计时面：本包不承担载荷解释义务，直接返回 `STFS_OK`
 * （旧面行为一字不动）。解码失败码只记**首个**（收场优先级 ①），
 * 「未知语义」只记事实、不当失败码（收场优先级 ②），不猜、不静默跳过。
 */
static stfs_status_t ck_replay_decide(stfs_journal_context_t *ctx,
                                      const stfs_journal_replay_wiring_t *wiring,
                                      stfs_replay_report_t *report,
                                      const stfs_journal_head_prefix_t *p,
                                      const stfs_journal_parent_entry_t *e,
                                      stfs_cluster_t owner_cluster,
                                      uint32_t slot)
{
    const stfs_journal_replay_wiring_slot_t *w;
    stfs_journal_replay_record_t rec;
    stfs_journal_decode_verdict_t verdict;
    stfs_status_t rc;

    (void)ctx;
    if (report == NULL) {
        return STFS_OK;
    }
    w = ck_wiring_slot(wiring, p->layer);
    if (w == NULL || w->decode == NULL) {
        report->entries_unwired += 1u;
        return STFS_ERR_NOT_SUPPORTED;
    }

    ck_zero(&rec, sizeof(rec));
    rec.kind = p->layer;
    rec.slot = slot;
    rec.owner_cluster = owner_cluster;
    rec.owner_folder_id = p->folder_id;
    rec.length_clusters = e->length_clusters;
    rec.state = (uint32_t)e->state;
    rec.entry_type = (uint32_t)e->type;
    rec.owner_generation = p->generation;
    rec.entry = *e;

    ck_zero(&verdict, sizeof(verdict));
    verdict.struct_size = (uint32_t)sizeof(verdict);

    report->decode_calls += 1u;
    rc = w->decode(w->cookie, &rec, &verdict);
    if (rc == STFS_ERR_NOT_SUPPORTED) {
        report->entries_unknown += 1u; /* 看不懂是一个事实，不是一次失败 */
        return rc;
    }
    if (rc != STFS_OK) {
        report->entries_failed += 1u;
        if (report->first_error == 0u) {
            report->first_error = (uint32_t)rc; /* 收场优先级 ①：首个失败码 */
        }
        return rc;
    }
    if (verdict.applied == 0u) {
        /*
         * 懒解码（答 OK 却既没落定、也没声明"无需落定"）：按**未建立语义**计红。
         * 让 `applied == 0` 也算"解释过了"就是把假绿放进来。
         */
        report->entries_unknown += 1u;
        return STFS_ERR_NOT_SUPPORTED;
    }
    report->entries_explained += 1u;
    report->owner_bytes += verdict.payload_bytes;
    return STFS_OK;
}

static stfs_status_t ck_replay_core(stfs_journal_context_t *ctx,
                                    const stfs_journal_replay_wiring_t *wiring,
                                    stfs_replay_timing_t *timing,
                                    stfs_replay_report_t *report)
{
    ck_state_t *st;
    stfs_status_t rc;
    uint32_t i;
    int ok = 1;

    rc = ck_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    ck_zero(timing, sizeof(*timing));
    timing->struct_size = (uint32_t)sizeof(*timing);

    st = ck_lookup(ctx, 1);
    if (st == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    rc = ck_ensure(ctx, st);
    if (rc != STFS_OK) {
        return rc;
    }
    if (st->step_count == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }

    for (i = 0u; i < st->step_count; i++) {
        stfs_journal_head_prefix_t p;
        uint32_t slot;

        rc = ck_read_head(ctx, st->nodes[i].cluster, &p);
        if (rc != STFS_OK) {
            ok = 0; /* 头记录读不回来：如实降级为"这次重放不完整" */
            continue;
        }
        timing->nodes += 1u;
        timing->generation = p.generation;
        for (slot = 0u; slot < p.entry_count; slot++) {
            stfs_journal_parent_entry_t e;

            timing->entries_seen += 1u;
            rc = stfs_journal_entry_read(ctx, st->nodes[i].cluster, ck_head_buf(ctx),
                                         ctx->payload_bytes, slot, &e);
            if (rc == STFS_OK) {
                timing->entries_replayed += 1u;
                rc = ck_replay_decide(ctx, wiring, report, &p, &e,
                                      st->nodes[i].cluster, slot);
                if (rc != STFS_OK) {
                    ok = 0; /* 未解释/未接线也是"这次重放不完整"，如实记 */
                }
            } else {
                timing->entries_rejected += 1u; /* 不许静默吞：坏条目如实计数 */
                ok = 0;
            }
        }
    }
    timing->tree_ok = (ok != 0) ? 1u : 0u;
    timing->elapsed_ms = 0u; /* 实现层无宿主时钟；由调用方按自身时钟回填 */
    /*
     * 层序表没建全 ⇒ **修复只覆盖了一部分树**。这时绝不能报绿：
     * 调用方如果只看返回码，就会把"修了一半"当成"修好了"——那正是静默降级。
     * 故：`tree_ok` 置 0（如实），返回码给 `BUFFER_TOO_SMALL`（本实现的访问容量到顶，
     * 不是"这棵树坏了"，也不是"这棵树没问题"——两个事实各自有名有姓）。
     */
    if (st->truncated != 0u) {
        timing->tree_ok = 0u;
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 6. 两个对外门面
 * ========================================================================== */

/** 计时面（旧面，`AC-50.10`）：ABI 与行为一字不动，只尽遍历 ＋ 校验 ＋ 计数的义务。 */
stfs_status_t stfs_journal_replay_timed(stfs_journal_context_t *ctx,
                                        stfs_replay_timing_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    return ck_replay_core(ctx, NULL, out, NULL);
}

/**
 * 接线面（生产面，B10）：遍历 ＋ 校验 ＋ **逐条交给归属层解释**。
 *
 * `out` 在**任何结局**下都已填好（可读、可留档）；收场码优先级见 `journal.h` §7.1：
 * ① 首个解释失败码 → ② 未知语义 / 未接线 / 接线表缺失 → ③ 遍历不完整 → ④ 全绿。
 */
stfs_status_t stfs_journal_replay_wired(stfs_journal_context_t *ctx,
                                        const stfs_journal_replay_wiring_t *wiring,
                                        stfs_replay_report_t *out)
{
    stfs_status_t rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    ck_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    if (ctx == NULL) {
        out->first_error = (uint32_t)STFS_ERR_INVALID_ARG;
        return STFS_ERR_INVALID_ARG;
    }
    rc = ck_wiring_check(wiring);
    if (rc != STFS_OK) {
        out->first_error = (uint32_t)rc;
        return rc;
    }
    out->wired = 1u;
    out->wiring_version = wiring->version;

    rc = ck_replay_core(ctx, wiring, &out->timing, out);
    if (rc != STFS_OK) {
        /* 只记首个错误：ck_replay_core 可能已由解码器记录了更早的 first_error，
         * 不能被末尾的遍历截断码（BUFFER_TOO_SMALL 等）覆盖。 */
        if (out->first_error == 0u) {
            out->first_error = (uint32_t)rc;
        }
        if (out->wired != 0u) {
            out->wired = 0u; /* 遍历没跑起来：不许让报告看起来像"解释过了" */
        }
        return rc;
    }
    if (out->first_error != 0u) {
        return (stfs_status_t)out->first_error; /* ① */
    }
    if (out->entries_unknown > 0u || out->entries_unwired > 0u) {
        out->first_error = (uint32_t)STFS_ERR_NOT_SUPPORTED;
        return STFS_ERR_NOT_SUPPORTED; /* ② 未解释干净 ⇒ 红，绝不假装重放已完成 */
    }
    if (out->timing.tree_ok == 0u) {
        out->first_error = (uint32_t)STFS_ERR_CORRUPT;
        return STFS_ERR_CORRUPT; /* ③ */
    }
    return STFS_OK; /* ④ */
}
