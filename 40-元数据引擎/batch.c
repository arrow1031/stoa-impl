/*
 * batch.c — StFS 开发包 40（元数据引擎）：批（batch）—— 多笔提交合成一次物理落盘
 * ============================================================================
 *
 * 为什么要有这一层（task-157，2026-12-16）：
 *   `stfs_meta_edit_commit()` 是全包**唯一**的元数据落盘路径（cow.c §0），每次提交都带
 *   三样"共享的"写：主体表根索引 + 脏分片、提交点（总账）、提交点前的顺序屏障。
 *   一次逻辑操作里若有多笔事务（典型形状：多成员文件逐成员更新同一个 FILE 主体、
 *   批量建目录项），那份"表 + 提交点 + 屏障"会被重复写 N 次。写入耐久性默认开启后，
 *   每一次重复都各配一次屏障 ⇒ 代价直接乘上 N。
 *
 * 批只推迟**共享的那一半**，不推迟对象本身：
 *   批内每笔：主体镜像更新（阶段 A）+ 用户对象 CoW 到新簇（阶段 A2a/A3/C），
 *            此刻没有任何指针指向新簇 ⇒ **对外不可见**；
 *   批结束时：主体表（根索引 + 脏分片）+ 提交点**只写一次**（阶段 A1b/B/C/C2/D/E）。
 *
 * "批内可见、盘上不可见"这条边界是**故意的**：多成员写的第 2 个成员必须读到第 1 个
 * 成员改过的 FILE 主体（否则会互相覆盖）。可见性因此分两层：内存镜像（立即）与提交点
 * （batch_end）。崩在中间 ⇒ 盘上仍是批开始前的状态（判据②：读回旧值）。
 *
 * 为什么脏分片可以"攒"：`stfs_meta_subject_stage_chain()` 是**无状态推导**——它拿镜像
 * 逐片算 CRC 并与 `subject_chain.slots[].crc32c`（上次提交时的值）比较得出脏片集合。
 * 批内不落表 ⇒ 上次提交的 CRC 不动 ⇒ 批结束时那次推导自然得到**整批累积的**脏片集合。
 * 因此这里不需要另存一份脏片位图，也就不会与真相漂移。
 *
 * 边界（谁能进批 / 谁必须立即提交）：见 `meta.h` 的 `stfs_meta_batch_begin()` 注释。
 * 简单说：只有"用户对象 + 主体表镜像"这种形状能进批；结构变更（VOLUME 世代）、
 * 移交、快照/子卷/引用计数表、主体转换收尾、检查点/flush 一律**立即提交**，
 * 在批开着的时候调它们 ⇒ 如实 `STFS_ERR_BUSY`（批状态不变）。
 *
 * 没有新增 ABI：契约里 `batch_open` 是**数据面环形缓冲**（stfs.h::batch_open，
 * capacity/slot_size/out_mapping），与"事务成批提交"不是一回事，故不借用这个名字；
 * 本层是 40 的**包内接口**（与 `stfs_meta_txn_*` 同层，比顶层 ABI 多一个卷句柄）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"

/* ==========================================================================
 * 1. 登记表（静态；与 txn 的 txn→volume 表同口径，见 meta_internal.h 的说明）
 * ========================================================================== */

static stfs_meta_batch_t g_batch[STFS_META_BATCH_SLOTS];
static uint32_t g_batch_seq = 0u;
/**
 * ★ task-197（2026-12-16）：**批内释放守卫**的计数（语义见 meta_internal.h 的声明处）。
 * 为什么放在本文件：批的登记表本来就是静态的（零动态分配、与 txn 登记表同口径），
 * 这条计数属于同一层「包内纪律」，不进公开上下文布局（零 ABI、零字节）。
 */
static uint32_t g_batch_release_violation = 0u;

void stfs_meta_batch_note_release_violation(void)
{
    g_batch_release_violation += 1u;
}

uint32_t stfs_meta_batch_release_violation_n(void)
{
    return g_batch_release_violation;
}

void stfs_meta_batch_release_violation_reset(void)
{
    g_batch_release_violation = 0u;
}

/** 找该卷的批槽（不论是否 open）；`create` = 允许占用空闲槽。 */
static stfs_meta_batch_t *batch_slot(stfs_meta_context_t *ctx, int create)
{
    uint32_t i;

    if (ctx == NULL) {
        return NULL;
    }
    for (i = 0u; i < (uint32_t)STFS_META_BATCH_SLOTS; i++) {
        if (g_batch[i].ctx == ctx) {
            return &g_batch[i];
        }
    }
    if (create == 0) {
        return NULL;
    }
    for (i = 0u; i < (uint32_t)STFS_META_BATCH_SLOTS; i++) {
        if (g_batch[i].ctx == NULL) {
            memset(&g_batch[i], 0, sizeof(g_batch[i]));
            g_batch[i].ctx = ctx;
            return &g_batch[i];
        }
    }
    return NULL;   /* 登记表满 ⇒ 如实拒绝（不抢别人的槽） */
}

stfs_meta_batch_t *stfs_meta_batch_of(stfs_meta_context_t *ctx)
{
    stfs_meta_batch_t *b = batch_slot(ctx, 0);

    return (b != NULL && b->open != 0u) ? b : NULL;
}

/* ==========================================================================
 * 2. 成员资格：谁能进批
 * ==========================================================================
 * 五条同时成立才推迟（否则这笔要么立即提交、要么被拒，见 cow.c 的挂点）：
 *   ① 有开着的批；
 *   ② 不改 VOLUME 世代（`bump_volume`：整卷结构变更）；
 *   ③ 不带移交（`pending_handover`：权威方切换必须当场落盘）；
 *   ④ 引用计数表**关着**（开着时一次提交里会夹带"计数表根/分片"的写，
 *      而计数的 undo 事务必须与提交点同一次落地 —— 批会把它拆成两段）；
 *   ⑤ 改动集里**只有用户对象**（`mirror == NONE`、`adopt_cluster == 0`）：
 *      表类对象（root/shard/refcount）由 batch_end 自己组装一次，不能在这里来一份。
 */
uint32_t stfs_meta_batch_can_defer(stfs_meta_context_t *ctx, const stfs_meta_edit_t *edit)
{
    uint32_t i;

    if (ctx == NULL || edit == NULL) {
        return 0u;
    }
    if (stfs_meta_batch_of(ctx) == NULL) {
        return 0u;
    }
    if (edit->bump_volume != 0u || edit->pending_handover != 0u) {
        return 0u;
    }
    if (stfs_meta_refcount_enabled(ctx) != 0u) {
        return 0u;
    }
    for (i = 0u; i < edit->object_count; i++) {
        const stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->mirror != (uint32_t)STFS_META_MIRROR_NONE || o->adopt_cluster != 0u) {
            return 0u;
        }
    }
    return 1u;
}

/* ==========================================================================
 * 3. 回滚：把批内已分配的新簇全部归还，镜像回到盘上可见状态
 * ==========================================================================
 * 与 `stfs_meta_txn_abort()` 同一条纪律：暂存（这里 = 已写就位但无人引用的新版本）
 * 只在一个地方释放，否则两处各写一遍必然漂移。
 */
static void batch_discard(stfs_meta_context_t *ctx, stfs_meta_batch_t *b)
{
    uint32_t i;

    for (i = 0u; i < b->objects; i++) {
        if (b->obj[i].new_cluster != 0u && b->obj[i].clusters != 0u) {
            (void)stfs_meta_object_free(ctx, b->obj[i].new_cluster, b->obj[i].clusters);
        }
    }
    b->objects = 0u;
    /*
     * 镜像必须回到**盘上**状态：批内应用过的世代与指针一律作废。
     * 与 txn.c 的失败路径同一写法（再同步失败 ⇒ 镜像回到确定态"无行"，绝不半新半旧）。
     */
    if (stfs_meta_tables_load(ctx) != STFS_OK) {
        stfs_meta_ctx_i(ctx)->subject_table.head.count = 0u;
    }
    stfs_meta_subject_index_invalidate(ctx);   /* 批丢弃重载/清空镜像 ⇒ 主体哈希索引作废 */
    stfs_meta_dir_index_flush(ctx);   /* 批丢弃重载镜像 ⇒ 目录名内存索引作废 */
    stfs_meta_ctx_i(ctx)->cache_epoch += 1u;   /* 批丢弃：镜像重载后缓存世代前进 */
    if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
    stfs_meta_ctx_i(ctx)->map_epoch += 1u;
}

/**
 * 归还**本次收尾提交**刚分配的镜像对象（主体表根索引 / 脏分片）。
 *
 * 为什么必须有它：这些簇不在批的登记表里（它们到 `batch_end` 才被分配），而 txn.c 的
 * `edit_release_mirror_new()` 是那个文件的静态函数。漏还一次 = 每次失败的批漏
 * "根索引 + 脏分片"那么多簇，而且是**无人引用的失联簇**。
 */
static void batch_release_edit(stfs_meta_context_t *ctx, const stfs_meta_edit_t *edit)
{
    uint32_t i;

    for (i = 0u; i < edit->object_count; i++) {
        const stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->mirror != (uint32_t)STFS_META_MIRROR_NONE && o->new_cluster != 0u &&
            o->clusters != 0u) {
            (void)stfs_meta_object_free(ctx, o->new_cluster, o->clusters);
        }
    }
}

static void batch_clear(stfs_meta_batch_t *b)
{
    stfs_meta_context_t *ctx = b->ctx;

    memset(b, 0, sizeof(*b));
    b->ctx = ctx;   /* 槽仍归该卷（driver 关闭时才 detach） */
}

/* ==========================================================================
 * 4. 开始 / 结束 / 回滚 / 查询
 * ========================================================================== */

stfs_status_t stfs_meta_batch_begin(stfs_handle_t volume, uint32_t sync,
                                    stfs_meta_batch_info_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_batch_t *b;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_BEGUN ||
        stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_UNCERTAIN) {
        /* 批要跨多笔事务：在事务中间开批，边界说不清 ⇒ 如实拒绝。 */
        return (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_UNCERTAIN)
                   ? STFS_ERR_INTEGRITY_UNCERTAIN
                   : STFS_ERR_BUSY;
    }
    if (stfs_meta_batch_of(ctx) != NULL) {
        return STFS_ERR_BUSY;   /* 不可嵌套：嵌套的提交点语义没有定义，不发明 */
    }
    if (stfs_meta_refcount_enabled(ctx) != 0u) {
        /* 引用计数的 undo 事务必须与提交点同一次落地（见 can_defer ④） */
        return STFS_ERR_NOT_SUPPORTED;
    }
    /* ★task-210：批打开前先收掉待落的**提交点组**（批的回滚/重载假定盘上与镜像是同一版本；
     * 组关着 / 没有待落组 ⇒ 立即 OK、零 I/O）。 */
    rc = stfs_meta_commit_group_close(volume);
    if (rc != STFS_OK) {
        return rc;
    }
    b = batch_slot(ctx, 1);
    if (b == NULL) {
        return STFS_ERR_BUSY;   /* 登记表满 */
    }
    batch_clear(b);
    g_batch_seq += 1u;
    if (g_batch_seq == 0u) {
        g_batch_seq = 1u;
    }
    b->open = 1u;
    b->id = g_batch_seq;
    b->sync = sync;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->batch_id = b->id;
        out->open = 1u;
        out->sync = sync;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_batch_end(stfs_handle_t volume, stfs_meta_commit_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_batch_t *b;
    stfs_meta_edit_t *edit;   /* H-38：改动集从栈（原帧 4712B，edit 4568B）移入 work arena */
    uint32_t wmark;
    stfs_status_t rc;
    uint32_t i;
    uint32_t sync;
    uint64_t seq0;   /* 提交点事实的基值：用来区分"没提交"与"提交后清理失败" */

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    b = stfs_meta_batch_of(ctx);
    if (b == NULL) {
        /* 与 50 的窗口口径一致："空批"与"没批"必须可区分 ⇒ 没批报 NOT_FOUND。 */
        return STFS_ERR_NOT_FOUND;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_BEGUN) {
        return STFS_ERR_BUSY;   /* 事务还开着：提交点属于谁不清楚，先 commit/abort 它 */
    }
    sync = b->sync;
    if (b->commits == 0u) {
        /* 空批：零写、零提交点。不改盘、不推进 txn_id。 */
        batch_clear(b);
        if (out != NULL) {
            memset(out, 0, sizeof(*out));
            out->struct_size = (uint32_t)sizeof(*out);
            out->committed = 0u;
            out->txn_id = ctx->ledger.txn_id;
        }
        return STFS_OK;
    }

    /*
     * 组"收尾改动集"：只列**已经写就位**的用户对象（阶段 C 会跳过写、阶段 A 不会
     * 再动世代 —— 它们的 subject_mode 是 NONE、subject_index 是 -1）。真正要写的是
     * 主体表（根索引 + 脏分片，由 stage_chain 按镜像与上次提交的 CRC 差推导）+ 提交点。
     */
    /*
     * ★ 先"关批"再提交：`stfs_meta_edit_commit` 的入口挂点会看"有没有开着的批"，
     *   若此刻仍算开着，这次收尾提交就会被当成**批内的一笔**再推迟一次（自我递归：
     *   实测表现为 `batch_end` 返回 TXN_TOO_LARGE 或干脆不落提交点）。
     *   批的登记内容（对象表/笔数）仍在本槽里，下面的回滚路径照旧要用 ⇒ 只清 open。
     */
    wmark = stfs_meta_ctx_i(ctx)->work_used;
    edit = (stfs_meta_edit_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*edit));
    if (edit == NULL) {
        /* 工作区不足：按 meta.h 契约「失败⇒整批回滚」走既有 discard 归还已写就位的新簇并重载镜像；
         * 绝不能留下 open 批（唯一调用方 dir_purge_batch_flush 调前已清 pb.open，不会再来 abort，
         * 残留 open 批会让后续 batch_begin BUSY、逐条提交继续 defer 进僵尸批）。 */
        batch_discard(ctx, b);
        batch_clear(b);
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    b->open = 0u;
    memset(edit, 0, sizeof(*edit));
    edit->struct_size = (uint32_t)sizeof(*edit);
    edit->write_subject_table = 1u;
    edit->ledger_dirty = 1u;
    /*
     * 总账增量必须从**当前视图**取（与 txn.c 的 `txn_build_edit` 同一动作）：
     * 提交点写的是"新总账 = 视图 + 本次改动"，留 0 等于声明"表指针/世代/对象 ID
     * 全为 0"，`stfs_meta_ledger_commit` 会如实地拒绝（实测 INVALID_ARG）。
     */
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit->ledger);
    for (i = 0u; i < b->objects; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[edit->object_count];

        memset(o, 0, sizeof(*o));
        o->desc = b->obj[i].desc;
        o->clusters = b->obj[i].clusters;
        o->new_cluster = b->obj[i].new_cluster;
        o->written = 1u;              /* 已写就位：阶段 C 跳过、重试不复用 */
        o->old_cluster = b->obj[i].old_cluster;
        o->old_clusters = b->obj[i].old_clusters;
        o->mirror = (uint32_t)STFS_META_MIRROR_NONE;
        o->ledger_field = (uint32_t)STFS_META_LFIELD_NONE;
        o->subject_mode = (uint32_t)STFS_META_SUBJ_NONE;
        o->subject_index = -1;
        o->content = NULL;            /* 已落簇，不需要内容缓冲（阶段 C 先判 written 再判 content） */
        edit->object_count += 1u;
    }
    seq0 = ctx->ledger.txn_id;
    /* ★task-210：batch_end 的收尾提交是**显式收口点**（盘上必须立刻有提交点）⇒ 挂起组提交，
     * 让它走同步 D/E 路径（批的失败分类/回滚按 seq0 判提交事实，不容许第三态）。 */
    stfs_meta_commit_group_suspend(ctx, 1u);
    rc = stfs_meta_edit_commit(ctx, edit, out);
    stfs_meta_commit_group_suspend(ctx, 0u);
    if (rc != STFS_OK) {
        /*
         * ★ 先判"提交点过没过"，再决定回不回滚（与 txn.c 的 C1 裁定同一条纪律）：
         *   `out->committed != 0` 或总账 txn_id 已推进 ⇒ 提交点已落，这次失败只是
         *   **提交后清理**（阶段 E 归还旧像）。此时批**已生效**：绝不按失败回滚（那会
         *   释放刚成为当前版本的簇 = 毁数据），也不算 ABORTED；如实把清理的错误上抛。
         */
        if ((out != NULL && out->committed != 0u) || ctx->ledger.txn_id != seq0) {
            batch_clear(b);
            stfs_meta_ctx_i(ctx)->work_used = wmark;
            return rc;
        }
        /*
         * 整批不可见：已分配的新簇全部归还（批内的用户对象 + 本次提交刚分配的
         * 镜像对象），镜像回到盘上状态。**不能只回滚"这一笔"** —— 批的承诺是全有或全无。
         */
        batch_release_edit(ctx, edit);
        batch_discard(ctx, b);
        batch_clear(b);
        stfs_meta_ctx_i(ctx)->work_used = wmark;
        return rc;
    }
    batch_clear(b);
    stfs_meta_ctx_i(ctx)->work_used = wmark;
    if (sync != 0u) {
        stfs_st_flush_result_t fr;

        fr.struct_size = (uint32_t)sizeof(fr);
        fr.shards_written = 0u;
        fr.device_barrier = 0u;
        fr.reserved0 = 0u;
        /* 提交点已落，这里失败只是"持久性未证"：如实上抛（调用方据此判断）。 */
        return stfs_meta_volume_flush(volume, sync, &fr);
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_batch_abort(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_batch_t *b;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    b = stfs_meta_batch_of(ctx);
    if (b == NULL) {
        return STFS_ERR_NOT_FOUND;
    }
    batch_discard(ctx, b);
    batch_clear(b);
    return STFS_OK;
}

/* 包内入口（cow.c 的推迟路径失败时用）：批整体作废 —— 与 abort 同一处置，只是不收句柄。 */
void stfs_meta_batch_abort_all(stfs_meta_context_t *ctx)
{
    stfs_meta_batch_t *b = stfs_meta_batch_of(ctx);

    if (b == NULL) {
        return;
    }
    batch_discard(ctx, b);
    batch_clear(b);
}

stfs_status_t stfs_meta_batch_state(stfs_handle_t volume, stfs_meta_batch_info_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_batch_t *b;

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    b = stfs_meta_batch_of(ctx);
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    if (b == NULL) {
        return STFS_ERR_NOT_FOUND;   /* 没有开着的批（不返回 OKe+0：那会让"空批"混淆） */
    }
    out->open = 1u;
    out->batch_id = b->id;
    out->commits = b->commits;
    out->objects = b->objects;
    out->superseded = b->superseded;
    out->sync = b->sync;
    return STFS_OK;
}

void stfs_meta_batch_detach(stfs_meta_context_t *ctx)
{
    stfs_meta_batch_t *b = batch_slot(ctx, 0);

    if (b == NULL) {
        return;
    }
    if (b->open != 0u) {
        /* 卷要关了还没 end：按 abort 处置（归还新簇 + 镜像回到盘上），不把簇留在盘上失联。 */
        batch_discard(ctx, b);
    }
    memset(b, 0, sizeof(*b));
}
