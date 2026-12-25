/*
 * recover.c — 开发包 50：恢复层（本批：总账来源探测 + 装载）
 * ============================================================================
 *
 * 本文件实现 `journal.h` 第 5 节：**日志层对"采用了哪一份总账、为什么"的如实陈述**，
 * 以及日志层的装载/卸载与观测入口。
 *
 * 为什么"如实上报"要单独成文件、单独成一组字段（`AC-50.9`）：
 *   总账的降级链是**自愈式**的——包 20 的 `ledger_parse` 在主总账校验不过时会直接用
 *   副总账并返回 `STFS_OK`，包 40 把它显式化为 `STFS_ERR_LEDGER_PRIMARY_CORRUPT`。
 *   对 50 而言，"我现在这份日志树是从哪一份总账的 `root_log_cluster` 出发的"是一个
 *   **必须能回答**的问题：答不上来，后续所有"日志树是不是权威"的判断都失去依据。
 *   故本层把 `source`（哪一份）+ `reason`（为什么）+ `degraded`（是否降级）三件事
 *   填进 `stfs_journal_recovery_report_t`，并把"降级"做成**需要调用方显式同意**的
 *   返回值（`stfs_journal_open()` 在未同意时返回 `LEDGER_PRIMARY_CORRUPT`），
 *   与包 40 的 `STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY` 同一取向
 *   （见 `StFS开发包/40-元数据引擎/开发包.md`「实现期裁定事项」第 2 条）。
 *
 * 本批**不做**的（后续批次按开发包 §九 推进）：
 *   · 日志**重放**（把未检查点的条目重放到最终状态）——需要 `70`/`90` 的载荷语义；
 *   · 碎片区备份那一级降级（`30 min–1.5 h` 档）——那是 `60`/碎片区的工作；
 *   · 检查点执行与升降层执行——`checkpoint.c` / `layer.c`。
 *
 * B10 演进注（2026-10-09）——上列「不做」的**现况**（原三条**一字未改**，只在此就近追加）：
 *   · 日志**重放**：本批**已做**「接线面 ＋ 可复现重建的证据」——
 *     `journal.h` §7.1 的 `stfs_journal_replay_wired()` 把「重放」从**计数**升级为
 *     **解释的接线**：遍历 ＋ 校验 ＋ 逐条把**量表事实**交给**归属层提供的解码器**；
 *     未接线 / 未知语义 / **懒解码**一律如实计红、收 `STFS_ERR_NOT_SUPPORTED`；
 *     接线表 `struct_size` / `version` 不符 ⇒ `INVALID_ARG`（「表填错」与「没接线」
 *     是两个都可见的事实）；用例另证「毁掉派生视图 ⇒ 从日志区头记录与父日志条目
 *     重建、逐字节相同」。
 *     **仍未做**的是**本包自己解释载荷**：载荷字节的语义按 `INV-4` 归各归属层
 *     （40 元数据意图 / 70 分配与脚印 / 90 文件夹布局），本包不越权解释。
 *   · 碎片区备份那一级降级（`30 min–1.5 h` 档）：**仍未做**（仍归 `60`/碎片区）。
 *   · 检查点执行与升降层执行：**已做**（`checkpoint.c`：自上而下推进 / 树自洽 /
 *     重放计时与接线面；`layer.c`：升降层计划与落实）——上列那一条是**首批**当时的
 *     陈述，保留在此作为历史记录，不改一字。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "journal.h"
#include "journal_internal.h"   /* 公开面收窄批：格式编解码 / 批量追加 / ctx_of 的实现面 */

/* ==========================================================================
 * 1. 总账来源探测（AC-50.9）
 * ========================================================================== */

stfs_status_t stfs_journal_ledger_probe(stfs_meta_context_t *meta,
                                        const stfs_journal_probe_options_t *opts,
                                        stfs_journal_recovery_report_t *out)
{
    stfs_meta_ledger_view_t view;
    stfs_status_t rc;
    uint32_t consent = 0u;

    if (meta == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts != NULL) {
        if (opts->struct_size < (uint32_t)sizeof(stfs_journal_probe_options_t)) {
            return STFS_ERR_INVALID_ARG;
        }
        consent = (opts->consent_degrade != 0u) ? 1u : 0u;
    }

    /*
     * 报告先清零再填：**任何结局下都必须填到"能回答是哪一份、为什么"**。
     * 这正是本函数的契约（`out` 在错误码下仍有效，与包 20/40 的例外同一口径）。
     */
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    memset(&view, 0, sizeof(view));
    view.struct_size = (uint32_t)sizeof(view);
    rc = stfs_meta_ledger_load(meta, &view);

    if (rc != STFS_OK && rc != STFS_ERR_LEDGER_PRIMARY_CORRUPT &&
        rc != STFS_ERR_LEDGER_SECONDARY_CORRUPT) {
        /*
         * 探测本身失败（IO 超时、上下文不合法…）：**来源未知**。
         * 这里刻意不写 BOTH_CORRUPT——"读不出来"与"两份都坏"是两件事，
         * 混称会让人以为盘上两份总账都坏了（`10-公共约定` §4 纪律一的精神）。
         */
        out->valid = 0u;
        out->degraded = 1u;
        out->source = STFS_JOURNAL_SOURCE_PRIMARY; /* valid == 0 时 source 无意义 */
        out->reason = STFS_JOURNAL_REASON_PROBE_FAILED;
        return rc;
    }

    /* —— 先把 40 给的事实原样搬过来（不清洗、不揣测） —— */
    out->valid = view.valid;
    out->copies_differ = (view.secondary_differ != 0u) ? 1u : 0u;
    out->secondary_corrupt = (view.secondary_corrupt != 0u) ? 1u : 0u;
    out->ext_invalid = (view.ext_valid == 0u) ? 1u : 0u;
    out->txn_id = view.txn_id;
    out->root_log_cluster = view.root_log_cluster;
    out->checkpoint_cluster = view.checkpoint_cluster;
    out->journal_total_bytes = view.journal_total_bytes;

    if (out->valid == 0u) {
        /* 没有任何可信副本：终局。绝不允许在这里"退回主副本假装还行"。 */
        out->degraded = 1u;
        out->source = STFS_JOURNAL_SOURCE_PRIMARY;
        out->reason = STFS_JOURNAL_REASON_BOTH_CORRUPT;
        return (rc != STFS_OK) ? rc : STFS_ERR_LEDGER_SECONDARY_CORRUPT;
    }

    if (view.from_secondary != 0u) {
        out->source = STFS_JOURNAL_SOURCE_SECONDARY;
        out->reason = STFS_JOURNAL_REASON_PRIMARY_CORRUPT;
        out->degraded = 1u;
    } else if (out->secondary_corrupt != 0u) {
        out->source = STFS_JOURNAL_SOURCE_PRIMARY;
        out->reason = STFS_JOURNAL_REASON_SECONDARY_CORRUPT;
        out->degraded = 0u;
    } else if (out->copies_differ != 0u) {
        /* 半写窗口：主可用、副落后（或反之）。采用了主副本，但"不一致"必须可见。 */
        out->source = STFS_JOURNAL_SOURCE_PRIMARY;
        out->reason = STFS_JOURNAL_REASON_COPIES_DIFFER;
        out->degraded = 0u;
    } else {
        out->source = STFS_JOURNAL_SOURCE_PRIMARY;
        out->reason = STFS_JOURNAL_REASON_NONE;
        out->degraded = 0u;
    }

    if (out->degraded != 0u && consent == 0u) {
        /* 降级必须显式同意：不允许"成功挂上、悄悄换了来源"。 */
        return STFS_ERR_LEDGER_PRIMARY_CORRUPT;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 2. 装载 / 卸载
 * ========================================================================== */

stfs_status_t stfs_journal_open(stfs_journal_context_t *ctx,
                                const stfs_journal_open_options_t *opts)
{
    stfs_journal_probe_options_t probe;
    stfs_status_t rc;
    uint32_t cluster_size;
    uint32_t payload_bytes;
    stfs_cluster_t root;

    if (ctx == NULL || opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size < (uint32_t)sizeof(stfs_journal_open_options_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((opts->flags & ~(STFS_JOURNAL_OPEN_READ_ONLY | STFS_JOURNAL_OPEN_ALLOW_DEGRADE |
                         STFS_JOURNAL_OPEN_NO_COMMIT_BARRIER |
                         STFS_JOURNAL_OPEN_NO_ROLL_GENERATION |
                         STFS_JOURNAL_OPEN_CALLER_BARRIER)) != 0u) {
        return STFS_ERR_INVALID_ARG; /* 未知标志必须被拒绝，而不是被当成 0 */
    }
    if (ctx->state == STFS_JOURNAL_STATE_OPEN) {
        return STFS_ERR_ALREADY_MOUNTED;
    }

    cluster_size = opts->cluster_size;
    if (cluster_size == 0u) {
        cluster_size = ctx->storage.geometry.cluster_size;
    }
    if (cluster_size == 0u) {
        cluster_size = STFS_STORAGE_DEFAULT_CLUSTER_SIZE; /* 与包 30 的默认档同一来源 */
    }
    if (cluster_size != 4096u && cluster_size != 16384u && cluster_size != 65536u) {
        return STFS_ERR_INVALID_ARG;
    }
    payload_bytes = STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(cluster_size);
    if (ctx->scratch == NULL ||
        ctx->scratch_bytes < STFS_JOURNAL_SCRATCH_BYTES(payload_bytes)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    ctx->flags = opts->flags;
    ctx->read_only =
        ((opts->flags & STFS_JOURNAL_OPEN_READ_ONLY) != 0u) ? 1u : 0u;
    ctx->cluster_size = cluster_size;
    ctx->payload_bytes = payload_bytes;
    ctx->storage_handle = STFS_HANDLE_INVALID;
    /*
     * 包 40 的卷句柄：**只认 opts 显式给的**。
     * 从 `ctx->meta` 里"读出"它需要解引用 40 的上下文内部字段，而
     * `meta_internal.h` 是禁用的（跨包只走公开面）；没给时如实留
     * `INVALID_HANDLE`，窗口类接口据此拒绝，而不是拿野句柄去写盘。
     */
    ctx->meta_handle = (opts->meta_handle != STFS_HANDLE_INVALID)
                           ? opts->meta_handle
                           : STFS_HANDLE_INVALID;
    memset(&ctx->stats, 0, sizeof(ctx->stats));
    ctx->stats.struct_size = (uint32_t)sizeof(ctx->stats);
    memset(&ctx->recovery, 0, sizeof(ctx->recovery));
    ctx->recovery.struct_size = (uint32_t)sizeof(ctx->recovery);

    rc = stfs_st_open(&ctx->storage, &ctx->storage_handle);
    if (rc != STFS_OK) {
        ctx->storage_handle = STFS_HANDLE_INVALID;
        return rc;
    }

    root = opts->root_cluster;
    if (ctx->meta != NULL) {
        memset(&probe, 0, sizeof(probe));
        probe.struct_size = (uint32_t)sizeof(probe);
        probe.consent_degrade =
            ((opts->consent_degrade != 0u) ||
             ((opts->flags & STFS_JOURNAL_OPEN_ALLOW_DEGRADE) != 0u))
                ? 1u
                : 0u;
        rc = stfs_journal_ledger_probe(ctx->meta, &probe, &ctx->recovery);
        if (rc != STFS_OK) {
            /* 报告已经填好（调用方仍可读 ctx->recovery 判断"哪一份、为什么"）。 */
            (void)stfs_st_close(ctx->storage_handle);
            ctx->storage_handle = STFS_HANDLE_INVALID;
            return rc;
        }
        if (root == 0u) {
            root = (stfs_cluster_t)ctx->recovery.root_log_cluster;
        }
    }

    if (root == 0u || root == (stfs_cluster_t)STFS_ST_CLUSTER_NONE) {
        (void)stfs_st_close(ctx->storage_handle);
        ctx->storage_handle = STFS_HANDLE_INVALID;
        /* 没有根就没有日志树：如实报"需恢复"，不假装空树可用。 */
        return STFS_ERR_RECOVERY_REQUIRED;
    }

    ctx->root_cluster = root;
    ctx->magic = STFS_JOURNAL_CONTEXT_MAGIC;
    ctx->state = STFS_JOURNAL_STATE_OPEN;
    return STFS_OK;
}

void stfs_journal_close(stfs_journal_context_t *ctx)
{
    if (ctx == NULL || ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return;
    }
    (void)stfs_st_close(ctx->storage_handle);
    ctx->storage_handle = STFS_HANDLE_INVALID;
    ctx->state = STFS_JOURNAL_STATE_CLOSED;
    ctx->magic = 0u;
    /*
     * **不关包 40 的上下文**：`ctx->meta` 是借用来的，所有权在它的宿主。
     * 借用方替所有权方做生命周期决定，正是"两个所有者"这类缺陷的来源。
     */
}

/* ==========================================================================
 * 3. 观测入口
 * ========================================================================== */

stfs_journal_context_t *stfs_journal_ctx_of(stfs_handle_t handle)
{
    stfs_journal_context_t *ctx = (stfs_journal_context_t *)(uintptr_t)handle;

    if (ctx == NULL || ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC) {
        return NULL;
    }
    return ctx;
}

const stfs_journal_stats_t *stfs_journal_stats(stfs_handle_t handle)
{
    stfs_journal_context_t *ctx = stfs_journal_ctx_of(handle);

    if (ctx == NULL || ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return NULL;
    }
    return &ctx->stats;
}

const stfs_journal_recovery_report_t *stfs_journal_recovery(stfs_handle_t handle)
{
    stfs_journal_context_t *ctx = stfs_journal_ctx_of(handle);

    if (ctx == NULL) {
        return NULL;
    }
    return &ctx->recovery;
}

/* ==========================================================================
 * 5b. `_ex` 形态：不透明内存块（人类 2026-11-11 裁定，B2b 前置）
 *
 * 内存块布局（**本层自己切分，调用方不碰**）：
 *   [0, ctx_off)                     ：stfs_journal_context_t（ctx_off = 8 字节对齐的 sizeof）
 *   [ctx_off, ctx_off + scratch_bytes)：工作缓冲（STFS_JOURNAL_SCRATCH_BYTES(payload)）
 * 两块在 stfs_journal_ctx_bytes() 里一次算足 —— 调用方只需要"一块内存 + 一个字节数"。
 * ========================================================================== */

/** 上下文段在一整块里的字节数（8 字节对齐：结构含 u64）。 */
static uint32_t jc_ctx_span(void)
{
    return (uint32_t)(((uint64_t)sizeof(stfs_journal_context_t) + 7ull) & ~7ull);
}

/** 本实现认识的簇大小（与 stfs_journal_open() 的判定**同一处规则**，不另立第二套）。 */
static uint32_t jc_cluster_size_known(uint32_t cluster_size)
{
    return (cluster_size == 4096u || cluster_size == 16384u || cluster_size == 65536u)
               ? 1u
               : 0u;
}

/** 块是否可用（非空 + 8 字节对齐）。未对齐直接拒：结构里有 u64，别指望 x86 帮你兜。 */
static uint32_t jc_blob_ok(const void *mem)
{
    return ((mem != NULL) && (((uintptr_t)mem & (uintptr_t)7u) == 0u)) ? 1u : 0u;
}

uint32_t stfs_journal_ctx_bytes(uint32_t cluster_size)
{
    uint32_t payload_bytes;

    if (jc_cluster_size_known(cluster_size) == 0u) {
        /* 0 不是"够用"，是"这个簇大小没法算"。调用方必须当成失败（不许当 0 字节可用）。 */
        return 0u;
    }
    payload_bytes = STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(cluster_size);
    return jc_ctx_span() + STFS_JOURNAL_SCRATCH_BYTES(payload_bytes);
}

stfs_status_t stfs_journal_attach_storage_ex(void *jctx_mem, uint32_t jctx_bytes,
                                             const stfs_st_context_t *storage)
{
    stfs_journal_context_t *ctx;
    uint32_t i;

    if (jc_blob_ok(jctx_mem) == 0u || storage == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (jctx_bytes < jc_ctx_span()) {
        /* 连上下文本身都放不下 ⇒ 立刻拒，不越界写。 */
        return STFS_ERR_NO_SPACE;
    }
    ctx = (stfs_journal_context_t *)jctx_mem;
    /* 只清上下文段（工作缓冲段不属于本函数）。 */
    for (i = 0u; i < jc_ctx_span(); i++) {
        ((uint8_t *)jctx_mem)[i] = 0u;
    }
    /* struct_size 在这里被当成"已 attach"的凭据：open_ex 据此拒"没装存储就打开"。 */
    ctx->struct_size = (uint32_t)sizeof(stfs_journal_context_t);
    ctx->storage = *storage;
    return STFS_OK;
}

stfs_status_t stfs_journal_open_ex(void *jctx_mem, uint32_t jctx_bytes,
                                   const stfs_journal_open_options_t *opts,
                                   stfs_cluster_t *out_root_cluster,
                                   uint32_t *out_payload_bytes)
{
    stfs_journal_context_t *ctx;
    stfs_status_t rc;
    uint32_t need;
    uint32_t cluster_size;

    if (jc_blob_ok(jctx_mem) == 0u || opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx = (stfs_journal_context_t *)jctx_mem;
    if (ctx->struct_size != (uint32_t)sizeof(stfs_journal_context_t)) {
        /* 没先 attach 存储层：本层**不猜**一份配置（猜错就是拿野句柄写盘）。 */
        return STFS_ERR_INVALID_ARG;
    }
    /* 簇大小按与 stfs_journal_open() 相同的三级取值，再判合法域。 */
    cluster_size = opts->cluster_size;
    if (cluster_size == 0u) {
        cluster_size = ctx->storage.geometry.cluster_size;
    }
    if (cluster_size == 0u) {
        cluster_size = STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
    }
    need = stfs_journal_ctx_bytes(cluster_size);
    if (need == 0u) {
        return STFS_ERR_INVALID_ARG;   /* 不认识的簇大小：与旧形态同一判定 */
    }
    if (jctx_bytes < need) {
        /* fail-closed：块不够就在**动盘之前**拒。绝不"先开起来再说"。 */
        return STFS_ERR_NO_SPACE;
    }
    /* 工作缓冲由本层切分：调用方不需要也不应该自己算第二块。 */
    ctx->scratch = ((uint8_t *)jctx_mem) + jc_ctx_span();
    ctx->scratch_bytes = jctx_bytes - jc_ctx_span();

    /* 40 的上下文：只经公开面解析（不猜私有字段）。解析不到即拒。 */
    if (opts->meta_handle != STFS_HANDLE_INVALID) {
        ctx->meta = stfs_meta_ctx_of(opts->meta_handle);
        if (ctx->meta == NULL) {
            ctx->scratch = NULL;
            ctx->scratch_bytes = 0u;
            return STFS_ERR_INVALID_HANDLE;
        }
    }

    rc = stfs_journal_open(ctx, opts);
    if (rc != STFS_OK) {
        return rc;
    }

    /*
     * 裁定 2026-11-12（drv-win 提出、Lead 采纳）：**open 成功即已绑好 40，原子完成**。
     *
     * 为什么由本层做而不是让调用方补两步：本层手上**同时**有 `opts->meta_handle` 与
     * `jctx_mem`，而 `stfs_journal_wire_meta_commit()` 本来就是本包的函数。让调用方
     * "打开之后再 bind 一次、再挂一次 hook" 会留下**半接线状态**（打开了但 40 不知道、
     * 或 40 知道但没有提交点桥）——Linux 驱动那边实际就漏了 hook 那一步，症状是
     * "日志区是空的，却谁也没报错"。
     *
     * 顺序固定，不可对调：先 `bind`（40 的 `checkpoint` 面要看得见日志）→ 再挂桥
     * （桥在 `stfs_meta_edit_commit` 的阶段 C1b 才会被调用，它看到的是已绑定的日志）。
     * 任一步失败 ⇒ **回滚到未接线** + 关掉日志，绝不留半绑状态。
     */
    if (opts->meta_handle == STFS_HANDLE_INVALID) {
        /* 没给卷 ⇒ 按契约**不绑**。但"跳过"必须被看见（不静默）：计数 +1，理由写在上头。 */
        ctx->stats.meta_bind_skipped += 1u;
    } else {
        rc = stfs_meta_journal_bind(opts->meta_handle, (void *)ctx, jctx_bytes);
        if (rc != STFS_OK) {
            /*
             * 回滚成**未开**：`stfs_journal_close()` 把 `state` 置 CLOSED、`magic` 清零、
             * 存储句柄作废；再把 `meta_handle` 归位 —— 否则下一次 open 会带着一个
             * "上一个卷的句柄"去绑（那正是"把前一个卷的钩子挂到新卷上"的入口）。
             */
            ctx->stats.meta_bind_failures += 1u;
            ctx->meta_handle = STFS_HANDLE_INVALID;
            stfs_journal_close(ctx);
            return rc;
        }
        rc = stfs_meta_journal_set_commit_hook(opts->meta_handle,
                                               stfs_journal_wire_meta_commit, NULL);
        if (rc != STFS_OK) {
            /* 钩子没挂上 ⇒ 40 的"日志看得见"也要撤掉：否则 40 认为有日志、提交点却不落条目
             * （半接线比不接线更坏：它让恢复侧以为"这段历史没有提交"，而其实提交过）。 */
            ctx->stats.meta_bind_failures += 1u;
            (void)stfs_meta_journal_bind(opts->meta_handle, NULL, 0u);
            ctx->meta_handle = STFS_HANDLE_INVALID;
            stfs_journal_close(ctx);
            return rc;
        }
        ctx->stats.meta_bind_ok += 1u;
    }

    if (out_root_cluster != NULL) {
        *out_root_cluster = ctx->root_cluster;
    }
    if (out_payload_bytes != NULL) {
        *out_payload_bytes = ctx->payload_bytes;
    }
    return STFS_OK;
}

void stfs_journal_close_ex(void *jctx_mem)
{
    stfs_journal_context_t *ctx = (stfs_journal_context_t *)jctx_mem;

    if (ctx == NULL) {
        return;   /* 与 stfs_journal_close() 同规：NULL 无操作 */
    }
    /*
     * 与 `stfs_journal_open_ex()` **对称**：open 成功即已绑好 40 ⇒ close 必须解绑，
     * 否则 40 手里留着指向这块调用方内存的指针 —— 调用方一释放就是**悬空指针**，
     * 下一次 `stfs_meta_edit_commit` 会对着已释放的内存调桥（最坏的一类错）。
     * 顺序与 open 相反：先摘桥、再解绑（摘桥之后 40 就不会再进这条链）。
     */
    if (ctx->meta_handle != STFS_HANDLE_INVALID) {
        (void)stfs_meta_journal_set_commit_hook(ctx->meta_handle, NULL, NULL);
        (void)stfs_meta_journal_bind(ctx->meta_handle, NULL, 0u);
        ctx->meta_handle = STFS_HANDLE_INVALID;
    }
    stfs_journal_close(ctx);
}

stfs_status_t stfs_journal_head_read_ex(void *jctx_mem, stfs_cluster_t log_cluster,
                                        uint8_t *head_out, uint32_t head_bytes,
                                        stfs_journal_head_prefix_t *out_prefix)
{
    if (jctx_mem == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 逐项转发：语义只有一份实现（stfs_journal_head_read），_ex 不做第二套。 */
    return stfs_journal_head_read((stfs_journal_context_t *)jctx_mem, log_cluster,
                                  head_out, head_bytes, out_prefix);
}

stfs_status_t stfs_journal_head_write_ex(void *jctx_mem, stfs_cluster_t log_cluster,
                                         const uint8_t *head, uint32_t head_bytes)
{
    if (jctx_mem == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    return stfs_journal_head_write((stfs_journal_context_t *)jctx_mem, log_cluster,
                                   head, head_bytes);
}

/* ══════════════════════════════════════════════════════════════════════
 * 计时面的 `_ex` 形态（驱动"零包内头"B5 1/5）
 *
 * 这一层**只做两件事**：把不透明内存变回类型化指针、把三道闸门走一遍。
 * **不**复制重放逻辑 —— 复制一份就会立刻与 `stfs_journal_replay_timed()` 分叉，
 * 而"重放"是本包最不能有两套口径的地方（判据树 `tree_ok` 只能有一个算法）。
 * ══════════════════════════════════════════════════════════════════════ */
/* ══════════════════════════════════════════════════════════════════════
 * 几何登记的 `_ex` 形态（驱动"零包内头"B5）：只做形态适配，不做第二份几何逻辑。
 *
 * 几何**只有一份**：这块内存里的 `storage.geometry`（attach 时由驱动填、open 时补全）。
 * 不再多收 partition_sectors/cluster_size —— 同一事实两份数字时没有裁决规则。
 * ══════════════════════════════════════════════════════════════════════ */
stfs_status_t stfs_journal_region_set_from_geometry_ex(void *jctx_mem, uint32_t jctx_bytes,
                                                      uint32_t zone_count)
{
    stfs_journal_context_t *ctx;
    uint32_t need;

    /* ① 不透明内存：非空 + 8 字节对齐（`_ex` 组同一个判据）。 */
    if (jc_blob_ok(jctx_mem) == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* ② magic / state：与 `stfs_journal_stats()` 同一个判定点。 */
    ctx = stfs_journal_ctx_of((stfs_handle_t)(uintptr_t)jctx_mem);
    if (ctx == NULL || ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return STFS_ERR_INVALID_ARG;
    }
    /* ③ 字节数必须够这块上下文（簇大小取自上下文自己）。 */
    need = stfs_journal_ctx_bytes(ctx->cluster_size);
    if (need == 0u || jctx_bytes < need) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * ④ **片数策略收在本层**：`zone_count == 0` ⇒ 用包 30 的默认片数
     * （`STFS_STORAGE_ZONE_DEFAULT_COUNT` = 3，对应设计稿外/中/内三圈）。
     *
     * 为什么不让驱动自己填这个数：linux 与 windows 两个驱动各填一次，两处必然漂；
     * 让驱动去调 30 的 `stfs_st_zone_plan()` 又会把 30 拖进内核子表。
     * 片数是**策略**，策略归 30（它的 `[MIN_COUNT, MAX]` 区间才是权威），本层只**取它的默认值**，
     * 不自己发明数字。`zone_count == 0` 因此是"按默认片数"的意思，**不是**"不分片"。
     */
    if (zone_count == 0u) {
        zone_count = (uint32_t)STFS_STORAGE_ZONE_DEFAULT_COUNT;
    }
    /* ⑤ 转调：划分、校验、登记都在既有实现里（含"几何压住元数据 ⇒ 原样上抛且不登记"）。 */
    return stfs_journal_region_set_from_geometry(ctx, zone_count);
}

stfs_status_t stfs_journal_replay_ex(void *jctx_mem, uint32_t jctx_bytes,
                                     stfs_replay_timing_t *out)
{
    stfs_journal_context_t *ctx;
    uint32_t need;

    /* ① 不透明内存：非空 + 8 字节对齐（复用 `_ex` 组的同一个判据）。 */
    if (jc_blob_ok(jctx_mem) == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* ② magic / state：与 `stfs_journal_stats()` **同一个判定点**（不另写第二份）。
     *    不符 ⇒ 如实拒（不崩、不返回 OK）—— 把"这不是一块打开的日志上下文"说清楚。 */
    ctx = stfs_journal_ctx_of((stfs_handle_t)(uintptr_t)jctx_mem);
    if (ctx == NULL || ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return STFS_ERR_INVALID_ARG;
    }
    /* ③ 字节数必须够这块上下文（簇大小取自上下文自己 ⇒ 与 `open_ex` 同一算法）。 */
    need = stfs_journal_ctx_bytes(ctx->cluster_size);
    if (need == 0u || jctx_bytes < need) {
        return STFS_ERR_INVALID_ARG;
    }
    /* ④ 转调既有实现：语义只有一份。 */
    return stfs_journal_replay_timed(ctx, out);
}

