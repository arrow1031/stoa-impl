/*
 * layer.c — 开发包 50：升降层执行与移交窗口
 * ============================================================================
 *
 * 覆盖 `AC-50.5` / `AC-50.6` / `AC-50.7` / `AC-50.12` / `AC-50.13`。
 *
 * 四件事，各有其"不做"的一面（这一面同样是要交付的）：
 *
 *   1. **升层判定**（`plan_upgrade`）：只出计划，**不碰任何字节**。
 *      "从未在子文件夹里创建过文件"时必须 `defer`——不分配、不变更主体、不递增
 *      世代（设计稿 §10.1 的"不消耗额外空间"）。这条"不做"是 `AC-50.5` 的正题。
 *   2. **层标识落实**（`layer_apply`）：只改头记录的 `layer` 与 `generation`，
 *      条目区与数据区一字不动。
 *   3. **主体冻结**：**不在本文件实现**——冻结/转换/世代递增是包 40 的能力
 *      （`meta.h` 的 `stfs_meta_subject_freeze/convert/handover`）。本文件只
 *      编排"先冻结旧主体、再启用新身份"的次序，冻结后拒绝新写入由 40 承担
 *      （`AC-50.6` 断言的就是这条链路真到达 40 的闸门，而不是被 50 静默接受）。
 *   4. **移交窗口**（`window_*`）：越半数是**资格**，窗口边界才是**执行时机**
 *      （`10-公共约定` §6 移交裁定）。空窗口必须是**完全无操作**。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "journal.h"

/* freestanding：UEFI 目标**没有** `<string.h>`。
 * 教训（CI #54 红）：本文件曾 `#include <string.h>` 用 `memset`——**Windows 本地能过**
 * （zig 借到宿主头），**Linux runner 上必红**：`fatal error: 'string.h' file not found`。
 * 本包既有做法是**显式循环**（见 `journal_layout.c` 的 `jr_all_zero`），此处照此内联清零助手，
 * 不引入任何 libc 依赖。（另：`stfs_pkg.py` 已加机械检查——UEFI 源不得包含任何系统头。） */
static void ly_zero(void *ptr, size_t n)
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

/** 上下文是否可用于 IO（与 journal_layout.c 同一判据：magic + state）。 */
static stfs_status_t ly_ctx_usable(const stfs_journal_context_t *ctx)
{
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 1. 升层 / 降层：计划（只出决策，不改字节）
 * ========================================================================== */

stfs_status_t stfs_journal_plan_upgrade(const stfs_journal_upgrade_request_t *req,
                                        uint32_t journal_total_bytes,
                                        stfs_journal_layer_plan_t *out)
{
    if (req == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->struct_size < (uint32_t)sizeof(stfs_journal_upgrade_request_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->current_layer >= STFS_JOURNAL_LAYER_COUNT) {
        return STFS_ERR_INVALID_ARG;
    }
    ly_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->layer_from = req->current_layer;
    out->layer_to = req->current_layer;
    out->parent_slot = req->parent_slot;

    if (req->has_file_created == 0u) {
        /*
         * **从未创建文件**：保持"待变更"，什么都不做。
         * 注意这里**连日志区总量都不看**：升层的触发判定（日志量 > 分区 1%）
         * 归包 40，本函数只负责"是否要落实"。把判定塞进来就是越界。
         */
        (void)journal_total_bytes;
        out->defer = 1u;
        out->change_layer = 0u;
        return STFS_OK;
    }
    if (req->current_layer != STFS_JOURNAL_LAYER_BOTTOM) {
        /* 已在中间层及以上：没有"升"这件事可做（不是错误，是无事可做）。 */
        return STFS_OK;
    }
    out->change_layer = 1u;
    out->layer_to = STFS_JOURNAL_LAYER_MIDDLE;
    return STFS_OK;
}

stfs_status_t stfs_journal_plan_downgrade(const stfs_journal_downgrade_request_t *req,
                                          stfs_journal_layer_plan_t *out)
{
    if (req == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->struct_size < (uint32_t)sizeof(stfs_journal_downgrade_request_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->current_layer >= STFS_JOURNAL_LAYER_COUNT) {
        return STFS_ERR_INVALID_ARG;
    }
    ly_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->layer_from = req->current_layer;
    out->layer_to = req->current_layer;
    out->parent_slot = req->parent_slot;

    if (req->child_folder_count != 0u || req->current_layer == STFS_JOURNAL_LAYER_BOTTOM) {
        return STFS_OK; /* 还有子文件夹 / 本来就是底层：不改 */
    }
    /*
     * 子文件夹**全删** → 头簇标识改回"底层"（设计稿 §10 降层）。
     * 顶层与中间层都回到底层：数据层只有 3 层，回退的终点就是底层。
     */
    out->change_layer = 1u;
    out->layer_to = STFS_JOURNAL_LAYER_BOTTOM;
    return STFS_OK;
}

/* ==========================================================================
 * 2. 层标识落实（读改写头记录）
 * ========================================================================== */

stfs_status_t stfs_journal_layer_apply(stfs_journal_context_t *ctx,
                                       stfs_cluster_t log_cluster,
                                       const stfs_journal_layer_plan_t *plan,
                                       uint64_t *out_generation)
{
    stfs_status_t rc;

    rc = ly_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->read_only != 0u) {
        return STFS_ERR_READ_ONLY;
    }
    if (plan == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (plan->struct_size < (uint32_t)sizeof(stfs_journal_layer_plan_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (plan->layer_to >= STFS_JOURNAL_LAYER_COUNT) {
        return STFS_ERR_INVALID_ARG;
    }
    if (plan->change_layer == 0u) {
        return STFS_ERR_INVALID_ARG; /* 没有要落实的变更：调用方应先看计划 */
    }

    /*
     * 真正落地的动作只有一件事：把头记录的层标识改掉、世代号递增。
     * 走 `head_patch_layer` 而不是 `head_init`——后者会清零整段头记录、
     * 把内联段里的父日志条目一起抹掉（见该函数的说明）。
     */
    return stfs_journal_head_patch_layer(ctx, log_cluster, plan->layer_to, out_generation);
}

/* ==========================================================================
 * 3. 移交窗口（AC-50.12 / AC-50.13）
 *
 * 世代号的铁律（`10-公共约定` §6 "移交裁定"）：
 *   · 进度越过半数是**资格**（申报条件），窗口边界才是**执行时机**；
 *   · 世代号在**移交完成时**递增，**不在越线时**递增；
 *   · 空窗口**完全无操作**——不递增任何世代、不产生任何失效。
 * 因此"跨过半数"这个动作在 50 侧**不写任何字节**：它只体现为查询结果里的
 * `crossed_half == 1`，而 `handed_over` 仍为 0。本层不为此发明任何状态。
 * ========================================================================== */

/*
 * 把上下文的窗口累计账投影到调用方结果结构（**唯一账本**的投影，不另记一份数字）。
 *
 * `empty_window` 的口径与旧实现逐字相同：既没移交、也没世代变化 ⇒ 空窗口。
 * 只被 `window_commit` 用（`window_status` 的 empty_window 是**另一个问题**：
 * "窗口里有没有待办"，见该函数注释）。
 */
static void ly_window_project(const stfs_journal_context_t *ctx,
                              stfs_journal_window_result_t *out)
{
    uint32_t n = ctx->window_mutated_count;
    uint32_t k;

    if (n > (uint32_t)STFS_META_HANDOVER_MAX_MUTATIONS) {
        n = (uint32_t)STFS_META_HANDOVER_MAX_MUTATIONS;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->handed_over_count = ctx->window_handed_over;
    out->mutated_count = n;
    out->crossed_half_count = ctx->window_crossed_half;
    for (k = 0u; k < n; k++) {
        out->mutated[k] = ctx->window_mutated[k];
    }
    out->empty_window =
        (ctx->window_handed_over == 0u && n == 0u) ? 1u : 0u;
}

stfs_status_t stfs_journal_window_begin(stfs_journal_context_t *ctx,
                                        const stfs_journal_window_request_t *req,
                                        uint64_t *out_window_id)
{
    stfs_status_t rc;
    uint32_t i;

    rc = ly_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (req == NULL || out_window_id == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->struct_size < (uint32_t)sizeof(stfs_journal_window_request_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->flags != 0u) {
        return STFS_ERR_NOT_SUPPORTED; /* 未知标志一律拒绝，不静默忽略意图 */
    }
    if (req->subject_count > 16u) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (req->subject_count != 0u && req->subjects == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * 已有在途窗口 ⇒ 明确拒绝，**不**静默覆盖它的待办。
     *
     * 为什么必须有这一条：下面的清零 + 重填会把上一个窗口的 subject/target 表整个抹掉，
     * 而窗口号同时前进 —— 于是那个窗口**永远提交不了**（旧号提交 ⇒ 窗口号不符，见 commit），
     * 它的待办移交就这么消失了，且**没有任何一个返回值或计数说出这件事**。
     * "一次只开一个窗口"因此必须是一条被拒绝的事实，而不是一次安静的覆盖。
     */
    if (ctx->window_active != 0u) {
        return STFS_ERR_BUSY;
    }
    ly_zero(ctx->window_subject, sizeof(ctx->window_subject));
    ly_zero(ctx->window_target, sizeof(ctx->window_target));
    /* 新窗口从零开始记账（唯一账本见 journal.h 的 window_handed_over 段注释）。 */
    ctx->window_handed_over = 0u;
    ctx->window_mutated_count = 0u;
    ctx->window_crossed_half = 0u;
    ly_zero(ctx->window_mutated, sizeof(ctx->window_mutated));
    for (i = 0u; i < req->subject_count; i++) {
        ctx->window_subject[i] = req->subjects[i];
        if (req->targets != NULL) {
            ctx->window_target[i] = req->targets[i];
        }
    }
    ctx->window_subject_count = req->subject_count;
    ctx->window_id += 1u; /* 窗口号单调递增；0 留给"未开窗" */
    if (ctx->window_id == 0u) {
        ctx->window_id = 1u;
    }
    ctx->window_active = 1u;
    *out_window_id = ctx->window_id;
    return STFS_OK;
}

stfs_status_t stfs_journal_window_commit(stfs_journal_context_t *ctx,
                                         uint64_t window_id,
                                         stfs_journal_window_result_t *out)
{
    stfs_status_t rc;
    uint32_t i;

    rc = ly_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->window_active == 0u || ctx->window_id != window_id) {
        return STFS_ERR_INVALID_ARG; /* 窗口号不符：不许用错窗口执行移交 */
    }
    ly_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    /*
     * 空窗口：**一次 IO 都不做、一个世代都不动**。
     * 这里是"完全无操作"的落点——不写总账、不调 40 的转换、连日志都不落。
     * 它**故意排在"必须给 meta 句柄"这条校验之前**：空窗口下 50 没有任何理由
     * 需要 40 的句柄，若因为没给句柄就报错，反而把"无操作"变成了"一次失败"。
     */
    if (ctx->window_subject_count == 0u) {
        ctx->window_active = 0u;
        out->empty_window = 1u;
        return STFS_OK;
    }
    if (ctx->meta == NULL || ctx->meta_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE;
    }

    for (i = 0u; i < ctx->window_subject_count; i++) {
        stfs_subject_query_result_t q;
        stfs_meta_handover_result_t hr;

        ly_zero(&q, sizeof(q));
        q.struct_size = (uint32_t)sizeof(q);
        rc = stfs_meta_subject_query(ctx->meta_handle, &ctx->window_subject[i], &q);
        if (rc != STFS_OK) {
            continue; /* 主体已不可查询：不静默算作已移交 */
        }
        if (q.crossed_half != 0u) {
            /* 资格计数与执行计数**分开**：越半数的多、真正移交的是另一回事。 */
            ctx->window_crossed_half += 1u;
        }
        if (q.handed_over != 0u) {
            continue; /* 已移交：本窗口无事可做（空窗口的一种来源） */
        }
        ly_zero(&hr, sizeof(hr));
        hr.struct_size = (uint32_t)sizeof(hr);
        rc = stfs_meta_subject_handover(ctx->meta_handle, &ctx->window_subject[i],
                                        &ctx->window_target[i], &hr);
        if (rc != STFS_OK) {
            /* 窗口关闭，但**已发生的部分照旧回报**（与旧行为逐项一致：out 里是到失败点
             * 为止的累计，而不是被抹成 0）。账本只有上下文一份，此处只是投影。 */
            ctx->window_active = 0u;
            ly_window_project(ctx, out);
            return rc;
        }
        if (hr.empty_window != 0u) {
            continue;
        }
        ctx->window_handed_over += hr.handed_over_count;
        if (hr.mutated_count != 0u) {
            uint32_t k;

            for (k = 0u; k < hr.mutated_count; k++) {
                if (ctx->window_mutated_count >= STFS_META_HANDOVER_MAX_MUTATIONS) {
                    break; /* 上限即"如实回报到这个程度"，不越界写 */
                }
                ctx->window_mutated[ctx->window_mutated_count] = hr.mutated[k];
                ctx->window_mutated_count += 1u;
            }
        }
    }
    ctx->window_active = 0u;
    ly_window_project(ctx, out);
    return STFS_OK;
}

/* ==========================================================================
 * 3b. 窗口状态查询（维护者 2026-11-11 裁定 A1：查"当前已开窗口"，只读、无副作用）
 *
 * 与 `window_commit` 的分工：commit 是**执行**（会动盘、会递增世代），status 是**观察**
 * （一次 IO 都不做、一个字节都不改）。两者读的是同一份账（上下文的 window_* 累计项）。
 *
 * 两个不同的"空"（这是本入口存在的主要理由）：
 *   · **没窗口** ⇒ `STFS_ERR_NOT_FOUND`（out 仍被清零并填好 struct_size，可读）；
 *   · **空窗口** ⇒ `STFS_OK` 且 `empty_window == 1`。
 * 若把前者也回成 OK+0，调用方就再也分不清"我从没开过窗"与"我开了一个空窗"。
 *
 * `empty_window` 在**本入口**的含义是"窗口里**没有待办主体**"（`window_subject_count == 0`），
 * 而不是 commit 口径的"没有发生世代变化"：开窗期间移交尚未执行（边界才执行），
 * 后者在此恒真、无信息量。两种口径各自在头注释里写明，不混用。
 * ========================================================================== */

stfs_status_t stfs_journal_window_status(stfs_journal_context_t *ctx,
                                         stfs_journal_window_result_t *out)
{
    stfs_status_t rc;

    rc = ly_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * 出参的 struct_size **不**要求调用方预填：本包既有出参一律由本层写入
     * （见 window_commit 同位置），要求预填会让"memset 过的结果结构"被误拒。
     * 版本校验在 API 面（05）做，那里才持有 `stfs_window_result_t` 的契约。
     */
    ly_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    if (ctx->window_active == 0u) {
        return STFS_ERR_NOT_FOUND;
    }

    /* 待办为空 ⇒ 空窗口；否则如实报"有待办、尚未移交"（计数按此刻累计，见头注释）。 */
    out->empty_window = (ctx->window_subject_count == 0u) ? 1u : 0u;
    out->handed_over_count = ctx->window_handed_over;
    out->crossed_half_count = ctx->window_crossed_half;
    if (ctx->window_mutated_count != 0u) {
        uint32_t n = ctx->window_mutated_count;
        uint32_t k;

        if (n > (uint32_t)STFS_META_HANDOVER_MAX_MUTATIONS) {
            n = (uint32_t)STFS_META_HANDOVER_MAX_MUTATIONS;
        }
        for (k = 0u; k < n; k++) {
            out->mutated[k] = ctx->window_mutated[k];
        }
        out->mutated_count = n;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 4. 世代扫描（"完全无操作"的可观测证明）
 * ========================================================================== */

stfs_status_t stfs_journal_gen_scan(stfs_meta_context_t *meta,
                                    stfs_journal_fingerprint_t *table, uint32_t capacity,
                                    stfs_journal_gen_scan_result_t *out)
{
    uint32_t i;
    uint32_t written = 0u;
    uint32_t forgotten = 0u;

    if (meta == NULL || table == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (capacity == 0u || capacity > STFS_JOURNAL_FINGERPRINT_CAPACITY) {
        return STFS_ERR_INVALID_ARG;
    }
    ly_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    for (i = 0u; i < capacity; i++) {
        stfs_subject_t s;
        stfs_subject_query_result_t q;
        stfs_status_t rc;

        if (table[i].kind == 0u && table[i].a == 0u && table[i].b == 0u &&
            table[i].generation == 0u) {
            /*
             * 空槽：从未登记。**"世代 0"是这里的登记哨兵**——`10-公共约定` §6
             * 明确规定 0 不是合法世代，所以"该主体名下有 0 世代"这件事不可能出现
             * 在**已登记**的槽里。反过来，用"一次查询成功过"当哨兵是错的：
             * 首次登记时旧值是 0、新值也可能被判为 0，那一槽就会永远被当成空的
             * （自查实测：基线扫描 `scanned == 0`，于是后面所有比对都失去意义）。
             */
            continue;
        }
        ly_zero(&s, sizeof(s));
        s.kind = table[i].kind;
        s.a = table[i].a;
        s.b = table[i].b;
        ly_zero(&q, sizeof(q));
        q.struct_size = (uint32_t)sizeof(q);
        rc = stfs_meta_subject_query(meta->storage_handle, &s, &q);
        out->scanned += 1u;
        if (rc != STFS_OK) {
            /* 已不可查询（被丢弃/未知）：如实记为"忘记"，不假装世代未变。 */
            forgotten += 1u;
            table[i].generation = 0u;
            continue;
        }
        if (q.subject.gen != table[i].generation) {
            if (written < capacity) {
                out->mutated[written] = q.subject;
                written += 1u;
            }
            /*
             * 世代 0 不是合法世代（§6）：查询成功但它给 0，说明这一槽是**首次登记**，
             * 用 `q.subject.gen` 直接写会让哨兵仍是 0、下一轮又被当空槽。故首登时
             * 记 1（"已知存在"），此后才是真正的世代比较。
             */
            table[i].generation = (q.subject.gen != 0u) ? q.subject.gen : 1u;
        }
    }
    out->mutated_count = written;
    out->forgotten_count = forgotten;
    return STFS_OK;
}
