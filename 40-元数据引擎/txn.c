/*
 * txn.c — StFS 开发包 40（元数据引擎）：事务状态机与提交
 * ============================================================================
 *
 * 三种失败必须区分（`10-公共约定` §4 纪律一，开发包 40 关键设计点 2）：
 *
 *   | 结果 | 处置 | 事务状态 |
 *   | :--- | :--- | :--- |
 *   | 数据未写入（`TIMEOUT`） | **可重试** | 保持 BEGUN |
 *   | 可能写了一半（`CORRUPT`） | 靠 CRC32C 识别并丢弃 | ABORTED |
 *   | 已写入但完整性不确定（`INTEGRITY_UNCERTAIN`） | **不可重试**（重试会制造第二次不确定） | UNCERTAIN |
 *
 * 可见性边界是**提交**（开发包 40 关键设计点 3）。因此：
 *   - 暂存内容只在 `ctx->stage_memory` 里，没有任何镜像/指针引用它 → 天然不可见；
 *   - 提交时先写新对象（无人引用）→ 再换主体表指针 → 最后写总账（**提交点**）；
 *   - 提交前旧版本始终可读，提交后新版本全可见，**不存在半新半旧的可读状态**。
 *
 * 四个范围（`stfs_txn_scope_t`）的差异是**语义**，不在实现里抹平：
 *   - `FILE`：只许动 `FILE` 主体；
 *   - `MULTI_FILE`：可动 `FILE`/`FOLDER_LOG`/`CROSSFILE_ENTRY`，
 *     **可能进入跨文件区（包 60）**，延迟高于单文件 → `crossfile_possible = 1`；
 *   - `METADATA`（默认）：可动全部非 VOLUME 主体；
 *   - `STRUCTURAL`：额外可动 `VOLUME`，提交时递增 VOLUME 世代（**唯一**合法场景）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"

/* ==========================================================================
 * 1. 开始事务
 * ========================================================================== */

/* ★2026-12-28：驱动 diag `TxnCommitN` 的计数源（与 stats.txn_commits 同一提交点）。
 * 40 是提交点所有者，驱动不 include 包内头 ⇒ 用与 stfs_meta_dbg_blockio_n 同形的全局符号。
 *
 * 2026-12-31（R-12 D3 / task-27，v1.35.0）：原「txn → volume 解析」的定长登记表 `g_txn_reg`
 * 与 `stfs_meta_txn_reg_attach/detach`、`stfs_meta_txn_volume` 已整体删除（旧 API 形态退休，
 * 量测与 `_ex` 差 ≤ 噪声、无省时价值）；本包只保留显式带卷的 `stfs_meta_txn_commit/abort`。 */
unsigned long long stfs_meta_dbg_txn_commit_n = 0ull;

stfs_status_t stfs_meta_txn_begin(stfs_handle_t volume, uint32_t scope,
                                  uint64_t max_bytes, stfs_txn_id_t *out_txn,
                                  stfs_meta_txn_info_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t kinds;
    stfs_status_t rc;

    if (ctx == NULL || out_txn == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == STFS_META_TXN_BEGUN ||
        stfs_meta_ctx_i(ctx)->txn.state == STFS_META_TXN_UNCERTAIN) {
        /*
         * 不确定性状态必须由恢复流程处理（不能靠"再开一个事务"绕过）。
         * v1 单线程：同一卷同时只允许一个进行中的事务（并发模型未定，不发明）。
         */
        return (stfs_meta_ctx_i(ctx)->txn.state == STFS_META_TXN_UNCERTAIN)
                   ? STFS_ERR_INTEGRITY_UNCERTAIN
                   : STFS_ERR_TXN_CONFLICT;
    }
    kinds = stfs_meta_scope_kinds(scope);
    if (kinds == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->tables_present == 0u) {
        /* 没有主体表就没有"最小责任主体"可言：先建表（挂载期）再开事务。 */
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    memset(&stfs_meta_ctx_i(ctx)->txn, 0, sizeof(stfs_meta_ctx_i(ctx)->txn));
    stfs_meta_ctx_i(ctx)->txn.state = (uint32_t)STFS_META_TXN_BEGUN;
    stfs_meta_ctx_i(ctx)->txn.scope = scope;
    stfs_meta_ctx_i(ctx)->txn.id = ctx->ledger.txn_id + 1u; /* 提交序号与总账 txn_id 同源 */
    stfs_meta_ctx_i(ctx)->txn.max_bytes = max_bytes;
    stfs_meta_ctx_i(ctx)->txn.structural =
        (scope == (uint32_t)STFS_TXN_SCOPE_STRUCTURAL) ? 1u : 0u;
    *out_txn = stfs_meta_ctx_i(ctx)->txn.id;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->scope = scope;
        out->crossfile_possible =
            (scope == (uint32_t)STFS_TXN_SCOPE_MULTI_FILE) ? 1u : 0u;
        out->structural = stfs_meta_ctx_i(ctx)->txn.structural;
        out->allowed_kinds = kinds;
        out->txn = stfs_meta_ctx_i(ctx)->txn.id;
        out->max_bytes = max_bytes;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 2. 暂存（提交前对外不可见）
 * ========================================================================== */

stfs_status_t stfs_meta_txn_stage_write(stfs_handle_t volume,
                                        const stfs_subject_t *subject,
                                        uint32_t kind, uint64_t id,
                                        uint32_t owner_a, uint32_t owner_b,
                                        const uint8_t *payload, uint32_t payload_len)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_txn_slot_t *slot = NULL;
    stfs_meta_object_desc_t desc;
    stfs_meta_subject_entry_t *entry;
    uint32_t i, index = 0u, subject_mode, clusters;
    uint64_t cost;
    stfs_status_t rc;

    if (ctx == NULL || subject == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state != (uint32_t)STFS_META_TXN_BEGUN) {
        return STFS_ERR_TXN_ABORTED; /* 没有进行中的事务：先 begin */
    }
    if (payload == NULL && payload_len != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (kind != (uint32_t)STFS_META_OBJ_FOLDER_LOG &&
        kind != (uint32_t)STFS_META_OBJ_FILE) {
        return STFS_ERR_INVALID_ARG; /* 表类对象不接受用户暂存 */
    }
    if ((stfs_meta_scope_kinds(stfs_meta_ctx_i(ctx)->txn.scope) & (1u << subject->kind)) == 0u) {
        /* 范围不许动这类主体：**语义差异可见**，不在实现里抹平。 */
        return STFS_ERR_INVALID_ARG;
    }
    clusters = stfs_meta_object_clusters_for(payload_len, ctx->payload_bytes);
    if (clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        return STFS_ERR_TXN_TOO_LARGE;
    }
    cost = (uint64_t)clusters * ctx->ledger.cluster_size;
    if (stfs_meta_ctx_i(ctx)->txn.max_bytes != 0u &&
        stfs_meta_ctx_i(ctx)->txn.staged_bytes + cost > stfs_meta_ctx_i(ctx)->txn.max_bytes) {
        return STFS_ERR_TXN_TOO_LARGE; /* 事务过大：如实拒绝，不悄悄截断 */
    }

    /* 同一主体在本事务里只能换版一次：两次"整体换版"的语义是含糊的。 */
    for (i = 0; i < stfs_meta_ctx_i(ctx)->txn.touched_count; i++) {
        if (stfs_meta_ctx_i(ctx)->txn.touched[i].kind == subject->kind &&
            stfs_meta_ctx_i(ctx)->txn.touched[i].a == subject->a &&
            stfs_meta_ctx_i(ctx)->txn.touched[i].b == subject->b) {
            return STFS_ERR_TXN_CONFLICT;
        }
    }

    /* 冻结主体：拒绝新写入，**不得静默接受**（AC-40.6）。 */
    rc = stfs_meta_subject_index(ctx, subject, &index);
    if (rc == STFS_OK) {
        entry = &stfs_meta_ctx_i(ctx)->subject_table.entries[index];
        if (entry->state == (uint32_t)STFS_SUBJECT_STATE_FROZEN ||
            entry->state == (uint32_t)STFS_SUBJECT_STATE_CONVERTING) {
            return STFS_ERR_SUBJECT_FROZEN;
        }
        if (entry->state == (uint32_t)STFS_SUBJECT_STATE_DEAD) {
            return STFS_ERR_SUBJECT_UNKNOWN; /* 已丢弃的主体不再接受任何写入 */
        }
        subject_mode = (uint32_t)STFS_META_SUBJ_EXISTING;
    } else if (rc == STFS_ERR_SUBJECT_UNKNOWN) {
        subject_mode = (uint32_t)STFS_META_SUBJ_NEW;
        index = 0u;
    } else {
        return rc;
    }

    /* 找一个空槽（严格：不挤掉已暂存的对象）。 */
    for (i = 0; i < STFS_META_TXN_SLOTS; i++) {
        if (stfs_meta_ctx_i(ctx)->txn.slots[i].active == 0u) {
            slot = &stfs_meta_ctx_i(ctx)->txn.slots[i];
            break;
        }
    }
    if (slot == NULL) {
        return STFS_ERR_TXN_TOO_LARGE; /* 槽满：不静默丢弃 */
    }

    memset(&desc, 0, sizeof(desc));
    desc.kind = kind;
    desc.id = id;
    desc.owner_a = owner_a;
    desc.owner_b = owner_b;
    /*
     * 对象头的世代/代次在暂存时即按"提交后应有的值"写好：
     * 一次提交里同一主体最多递增一次（去重），故预测是精确的。
     */
    desc.gen = (subject_mode == (uint32_t)STFS_META_SUBJ_NEW)
                   ? 1u
                   : (stfs_meta_ctx_i(ctx)->subject_table.entries[index].subject.gen + 1u);
    desc.epoch = ctx->ledger.epoch + 1u;
    memset(slot, 0, sizeof(*slot));
    slot->content_off = (uint32_t)((size_t)i * (size_t)stfs_meta_ctx_i(ctx)->stage_stride);
    rc = stfs_meta_object_build(&desc,
                                payload, payload_len,
                                ctx->stage_memory + slot->content_off,
                                stfs_meta_ctx_i(ctx)->stage_stride, ctx->payload_bytes, &clusters);
    if (rc != STFS_OK) {
        return rc;
    }
    slot->active = 1u;
    slot->kind = kind;
    slot->id = id;
    slot->owner_a = owner_a;
    slot->owner_b = owner_b;
    slot->subject_index = (int32_t)index;
    slot->subject_mode = subject_mode;
    slot->payload_len = payload_len;
    slot->object_clusters = clusters;
    slot->subject = *subject;
    slot->subject.gen = desc.gen;
    stfs_meta_ctx_i(ctx)->txn.slot_count += 1u;
    stfs_meta_ctx_i(ctx)->txn.staged_bytes += cost;
    if (stfs_meta_ctx_i(ctx)->txn.touched_count < STFS_META_TXN_MAX_SUBJECTS) {
        stfs_meta_ctx_i(ctx)->txn.touched[stfs_meta_ctx_i(ctx)->txn.touched_count] = slot->subject;
        stfs_meta_ctx_i(ctx)->txn.touched_count += 1u;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 3. 提交 / 回滚
 * ========================================================================== */

/** 从暂存槽重建改动集（重试时复用已写好的新簇，避免重复分配）。 */
static stfs_status_t txn_build_edit(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit)
{
    uint32_t i;
    stfs_status_t rc;

    memset(edit, 0, sizeof(*edit));
    edit->struct_size = (uint32_t)sizeof(*edit);
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit->ledger);
    edit->ledger_dirty = 1u;
    for (i = 0; i < STFS_META_TXN_SLOTS; i++) {
        stfs_meta_txn_slot_t *s = &stfs_meta_ctx_i(ctx)->txn.slots[i];
        stfs_meta_edit_object_t *o;

        if (s->active == 0u) {
            continue;
        }
        o = &edit->objects[edit->object_count];
        memset(o, 0, sizeof(*o));
        o->desc.kind = s->kind;
        o->desc.id = s->id;
        o->desc.gen = s->subject.gen;
        o->desc.epoch = ctx->ledger.epoch + 1u;
        o->desc.owner_a = s->owner_a;
        o->desc.owner_b = s->owner_b;
        o->content = ctx->stage_memory + s->content_off;
        o->content_bytes = stfs_meta_ctx_i(ctx)->stage_stride;
        o->clusters = s->object_clusters;
        o->new_cluster = s->new_cluster;
        o->written = s->written;
        o->subject = s->subject;
        o->subject_mode = s->subject_mode;
        o->subject_index = -1;
        edit->object_count += 1u;
    }
    /*
     * 主体表必须与用户对象**同一次**提交落盘：世代号与"主体 → 对象"指针的
     * 权威都在那张表里。只写对象不改表，等于"新版本落盘了但没人指得着它"。
     */
    rc = stfs_meta_subject_table_stage(ctx, edit);
    if (rc != STFS_OK) {
        return rc;
    }
    return STFS_OK;
}

/**
 * 释放本改动集里**镜像来源**对象（主体表/快照表/子卷表/主体分片）已分配的新簇。
 *
 * 为什么单独一条：这些对象的暂存槽不在 `ctx->txn.slots`（那是**用户**对象的两槽），
 * 所以回滚时 `stfs_meta_txn_abort` 清不到它们 —— 实测（2026-10-26 midfailure N=6）
 * 残差恰好 1 簇就是"主体表像"的 new_cluster。镜像对象每次提交都由
 * `cow.c::edit_build_mirror_objects` 重新组装，不参与"重试复用"语义 ⇒ 失败后
 * 直接归还、并把 new_cluster/written 清零，下次重建时重新分配。
 */
static void edit_release_mirror_new(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit)
{
    uint32_t i;

    if (ctx == NULL || edit == NULL) {
        return;
    }
    for (i = 0u; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->mirror != (uint32_t)STFS_META_MIRROR_NONE && o->new_cluster != 0u &&
            o->clusters != 0u) {
            (void)stfs_meta_object_free(ctx, o->new_cluster, o->clusters);
            o->new_cluster = 0u;
            o->written = 0u;
        }
    }
}

/** 把提交结果回写到暂存槽（重试路径的关键：已分配/已写入的簇不再重复申请）。 */
static void txn_absorb_edit(stfs_meta_context_t *ctx, const stfs_meta_edit_t *edit)
{
    uint32_t i, n = 0u;

    for (i = 0; i < STFS_META_TXN_SLOTS; i++) {
        stfs_meta_txn_slot_t *s = &stfs_meta_ctx_i(ctx)->txn.slots[i];

        if (s->active == 0u || n >= edit->object_count) {
            continue;
        }
        s->new_cluster = edit->objects[n].new_cluster;
        s->written = edit->objects[n].written;
        n += 1u;
    }
}

/*
 * ★ 写侧记账（2026-12-08）：把**所有**提交路径的写字节累加进 `g_stfs_dbg_wb_commit`。
 *
 * 为什么包一层而不是在 16 个调用点各插一对快照：③a 审计发现漏记的就是「热路径提交点
 * （file.c:6439/6870/7410 等）从来没打点」—— 逐个补 16 处既易漏又易重，包成一个出口就
 * 天然覆盖全部调用者（dir.c 7 处、file.c 6 处、assembly.c 1 处…）。
 *
 * 约束：纯诊断，不改行为；只在 ctx 非空时读计数，失败路径也照实累加（那部分字节确实写了）。
 */
/* H-37：改动集实体由外层 txn_commit_inner 放在 ctx->txn_edit（见其注释），核心函数只用指针。 */
static stfs_status_t txn_commit_inner_edit(stfs_handle_t volume, stfs_meta_context_t *ctx, stfs_txn_id_t txn,
                                     uint32_t sync, stfs_seq_t *out_commit_seq,
                                     stfs_subject_t *affected, uint32_t *affected_count,
                                     stfs_meta_commit_result_t *out,
                                     stfs_meta_edit_t *edit)
{
    stfs_meta_commit_result_t cres;
    stfs_status_t rc;
    uint32_t i, need;
    uint64_t ledger_seq_before;   /* C1②：提交点事实（总账 txn_id）的基值 */

    if (ctx == NULL || edit == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (stfs_meta_ctx_i(ctx)->txn.id != txn) {
        return STFS_ERR_INVALID_ARG; /* 不是当前事务的 id */
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_UNCERTAIN) {
        /*
         * 不可重试：上一次提交"已写入但完整性不确定"（纪律一）。
         * 再试一次会制造第二次不确定。必须靠 CRC32C 事后核验 + 降级链处置。
         */
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_ABORTED) {
        return STFS_ERR_TXN_ABORTED;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_COMMITTED) {
        if (out_commit_seq != NULL) {
            *out_commit_seq = stfs_meta_ctx_i(ctx)->mounted_at_seq;
        }
        if (out != NULL) {
            memset(out, 0, sizeof(*out));
            out->struct_size = (uint32_t)sizeof(*out);
            out->committed = 1u;
            out->commit_seq = stfs_meta_ctx_i(ctx)->mounted_at_seq;
            out->txn_id = stfs_meta_ctx_i(ctx)->txn.id;
        }
        return STFS_OK; /* 幂等：重复提交不产生第二次写入 */
    }
    if (stfs_meta_ctx_i(ctx)->txn.state != (uint32_t)STFS_META_TXN_BEGUN) {
        return STFS_ERR_TXN_ABORTED;
    }

    rc = txn_build_edit(ctx, edit);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★task-210：告诉 edit_commit「失败时本 edit 的簇由 txn.c 自己收尾」——组回滚不在本笔里
     * 重复归还它的新簇（镜像对象由 edit_release_mirror_new 归还、用户对象由暂存槽/abort 归还）。
     * 直接调 edit_commit 的调用方（batch/snapshot/subvol/subject）留 0 ⇒ 组回滚须自行归还。 */
    edit->reserved0 = 1u;
    /* task-133 / B-01：写路径（任何事务提交）把“可能需要重放”粘在盘上 vol_attrs，
     * 与本次提交同一原子点；挂载期读它进 dirty 判定，重放判绿后由驱动显式清。 */
    edit->ledger.vol_attrs_set |= (uint64_t)STFS_VOLATTR_NEEDS_REPLAY;
    if (stfs_meta_ctx_i(ctx)->txn.structural != 0u) {
        edit->bump_volume = 1u; /* 结构变更范围：VOLUME 世代 +1（唯一合法场景） */
    }
    memset(&cres, 0, sizeof(cres));
    cres.struct_size = (uint32_t)sizeof(cres);
    /*
     * ★ C1（Lead 2026-11-12 裁定 ②）：**提交点的事实必须有一个不依赖出参的判据**。
     *
     * 为什么不能只看 `cres.committed`：`cow.c` 在提交点**之后**的失败路径（阶段 E）是
     *   `return rc`，**没有** `*out = res` ⇒ 出参仍是调用方 memset 的 0 ⇒ 「已提交」这件事
     *   在出参里看不见（实测：把阶段 E 改回上抛时，`cres.committed` 仍是 0，事务被记成
     *   ABORTED）。总账的 `txn_id` 则是**提交点自己推进**的，失败路径改不掉它。
     * 两路取或：ledger 不脏的提交（纯元数据、只动世代）不推进 txn_id，靠 `cres.committed` 兜。
     */
    ledger_seq_before = ctx->ledger.txn_id;
    rc = stfs_meta_edit_commit(ctx, edit, &cres);
    txn_absorb_edit(ctx, edit);

    if (rc != STFS_OK) {
        /*
         * ★ C1（Lead 2026-11-12 裁定，独立于阶段 E 的防御）：**先看提交事实，再按错误分类**。
         *
         * `cres.committed != 0` ⇒ 提交点已过，这次失败是**提交后清理**（例如阶段 E 归还旧像）。
         * 此时：
         *   · 绝不记 ABORTED —— 那是「确定未生效」，会让调用方重试 ⇒ 二次提交；
         *   · 绝不 `edit_release_mirror_new()` —— 镜像对象此刻就是**刚提交的活像**
         *     （主体表/快照表/子卷表），释放它 = 毁掉刚生效的元数据；
         *   · 错误码如实上抛（事实是「清理失败」，不是「成功」）。
         *
         * 与下面两条既有语义的关系（不许混）：TIMEOUT 判「数据没写进去」（可重试），
         *   INTEGRITY_UNCERTAIN 判「写了一半、是否生效不可判」（不可重试），
         *   本条判「**已生效**、只是清理失败」（不可重试、且**不能**当失败回报给上层去重试）。
         */
        /* ★task-210：判据是「提交点**推进**了」（>），不是「变了」（≠）——组提交回滚会把
         * ctx->ledger.txn_id 退回组前值（比 ledger_seq_before 小），用 != 会把回滚误判成已提交。 */
        if (cres.committed != 0u || ctx->ledger.txn_id > ledger_seq_before) {
            stfs_meta_ctx_i(ctx)->txn.state = (uint32_t)STFS_META_TXN_COMMITTED;
            stfs_meta_ctx_i(ctx)->stats.txn_commits += 1u;
            stfs_meta_dbg_txn_commit_n += 1ull;
            if (out != NULL) {
                *out = cres;
            }
            return rc;
        }
        /* ★ 失败回收（镜像侧）：用户对象留在暂存槽里交给 abort（保"重试复用"语义），
         *   镜像来源对象不属于任何槽 ⇒ 必须在这里归还，否则每次失败提交都漏簇。 */
        edit_release_mirror_new(ctx, edit);
        if (rc == STFS_ERR_TIMEOUT) {
            /*
             * "数据未写入" → 可重试：事务保持 BEGUN，镜像回到已提交状态
             * （新对象虽已写盘但无人引用，重试时复用其簇，不重复分配）。
             */
            if (stfs_meta_tables_load(ctx) != STFS_OK) {
                /* 再同步失败：镜像回到确定态（无行），绝不半新半旧 */
                stfs_meta_ctx_i(ctx)->subject_table.head.count = 0u;
            }
            stfs_meta_dir_index_flush(ctx);   /* 镜像重载 ⇒ 目录名内存索引作废 */
            stfs_meta_ctx_i(ctx)->cache_epoch += 1u;   /* P0/F2：镜像重载 ⇒ rdc 旧代不可信任 */
            if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
            stfs_meta_ctx_i(ctx)->map_epoch += 1u;   /* R1：镜像重载后 map-shard 缓存不可信 */
        } else if (rc == STFS_ERR_INTEGRITY_UNCERTAIN) {
            /*
             * 不可重试：状态置 UNCERTAIN，并要求恢复（不假装干净回滚）。
             * 但**内存镜像仍回到盘上可见状态**：不确定的是"是否已写入"，
             * 而"谁可见"不能跟着一起不确定——否则读者会在同一份上下文里
             * 看到一个从未提交过的版本。
             */
            stfs_meta_ctx_i(ctx)->txn.state = (uint32_t)STFS_META_TXN_UNCERTAIN;
            stfs_meta_ctx_i(ctx)->stats.txn_uncertain += 1u;
            /*
             * ★ T6（2026-11-11 人类裁定）：事务终局**不确定** ⇒ 向卷内事件队列投递一条
             *   `STFS_EVENT_APPEND_UNCERTAIN_PENDING`（"提交是否生效不可判"是可观察事实，不是错误码能替的：
             *   `stfs_meta_txn_commit` 已经把 `INTEGRITY_UNCERTAIN` 返回给调用方，但
             *   **下一次挂载的人看不到那次返回值** —— 他只能看队列）。
             *
             * 为什么生产者落在这里：这是 40 里**唯一**"提交点状态不可判"的终局时刻
             *   （`:379` 的 `STFS_ERR_INTEGRITY_UNCERTAIN` 分支），其余分支都能给出确定结论
             *   （ABORTED = 没生效、COMMITTED = 生效）。投递失败不改提交语义，只计 `ev_dropped`。
             */
            {
                stfs_deferred_event_t ev;

                (void)memset(&ev, 0, sizeof(ev));
                ev.struct_size = (uint32_t)sizeof(ev);
                ev.kind = (uint32_t)STFS_EVENT_APPEND_UNCERTAIN_PENDING;   /* = 3：追加/提交不确定待办 */
                (void)stfs_meta_event_push((stfs_handle_t)(uintptr_t)ctx, &ev, NULL);
            }
            if (stfs_meta_tables_load(ctx) != STFS_OK) {
                /* 再同步失败：镜像回到确定态（无行），绝不半新半旧 */
                stfs_meta_ctx_i(ctx)->subject_table.head.count = 0u;
            }
            stfs_meta_dir_index_flush(ctx);   /* 镜像重载 ⇒ 目录名内存索引作废 */
            stfs_meta_ctx_i(ctx)->cache_epoch += 1u;   /* P0/F2：镜像重载 ⇒ rdc 旧代不可信任 */
            if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
            stfs_meta_ctx_i(ctx)->map_epoch += 1u;   /* R1：镜像重载后 map-shard 缓存不可信 */
        } else {
            /* 确定未生效（含"可能半写"→ 由 CRC32C 识别并丢弃）：回滚并重同步镜像。 */
            stfs_meta_ctx_i(ctx)->txn.state = (uint32_t)STFS_META_TXN_ABORTED;
            stfs_meta_ctx_i(ctx)->stats.txn_aborts += 1u;
            /*
             * ★ task-157：批开着时**不许**从盘上重同步。
             *
             * 为什么："盘上那个版本"在批内不是权威 —— 批里前几笔的世代与对象指针
             *   只存在于内存镜像（它们的提交点在 batch_end）。重同步会把它们一并抹掉，
             *   而批的登记表里那些对象还在 ⇒ 批结束时要么写出缺行的表，要么拿已经作废的
             *   `old_cluster` 去回收**仍在用**的簇。
             * 什么时候会走到这里而批还开着：推迟路径在**任何副作用之前**就拒绝了这笔
             *   （容量上限 / 不可推迟的形状），镜像一字未改 ⇒ 镜像本来就是权威的批内状态。
             * 推迟路径中途失败时批已被整体作废（`stfs_meta_batch_abort_all()`，它自己会重同步）
             *   ⇒ 那时 `batch_of()` 已是空，本分支照旧重同步。
             */
            if (stfs_meta_batch_of(ctx) == NULL) {
                if (stfs_meta_tables_load(ctx) != STFS_OK) {
                    /* 再同步失败：镜像回到确定态（无行），绝不半新半旧 */
                    stfs_meta_ctx_i(ctx)->subject_table.head.count = 0u;
                }
                stfs_meta_dir_index_flush(ctx);   /* 镜像重载 ⇒ 目录名内存索引作废 */
                stfs_meta_ctx_i(ctx)->cache_epoch += 1u;   /* P0/F2：镜像重载 ⇒ rdc 旧代不可信任 */
                if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
            if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
                stfs_meta_ctx_i(ctx)->map_epoch += 1u;   /* R1：镜像重载后 map-shard 缓存不可信 */
            }
        }
        if (out != NULL) {
            *out = cres;
        }
        return rc;
    }

    stfs_meta_ctx_i(ctx)->txn.state = (uint32_t)STFS_META_TXN_COMMITTED;
    stfs_meta_ctx_i(ctx)->stats.txn_commits += 1u;
    stfs_meta_dbg_txn_commit_n += 1ull;
    if (out_commit_seq != NULL) {
        *out_commit_seq = cres.commit_seq;
    }
    /* `affected` 必须**恰好**覆盖实际变更的主体（AC-40.3）：只回报真变了世代的。 */
    need = edit->affected_count;
    if (affected_count != NULL) {
        uint32_t cap = *affected_count;

        *affected_count = need;
        if (affected != NULL && cap < need) {
            for (i = 0; i < cap; i++) {
                affected[i] = edit->affected[i];
            }
            if (out != NULL) {
                *out = cres;
            }
            /* 提交已生效（cres.committed = 1）：这里失败的只是回报。 */
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        if (affected != NULL) {
            for (i = 0; i < need; i++) {
                affected[i] = edit->affected[i];
            }
        }
    }
    if (sync != 0u) {
        stfs_st_flush_result_t fr;

        /*
         * B9 修：`out` 是**必填**（`stfs_st_flush` 明确拒 NULL ⇒ `INVALID_ARG`）。
         * 原先传 NULL 的后果不是"少一个结果"：每次 `sync != 0` 的提交都会在
         * **提交已生效之后**返回 `INVALID_ARG` —— 屏障从未真正下发，调用方却看到失败，
         * "持久性"这条如实回报的通道被整条掐断。
         *
         * 顺序保证由提交链自己负责（`stfs_meta_edit_commit` 的 C2 阶段：先新对象、
         * 屏障、后提交点；默认开）；本处是调用方要求的"返回即可持久"那一档：
         * `sync` 原样透传给设备屏障（力度由调用方给，本层不篡改）。
         */
        fr.struct_size = (uint32_t)sizeof(fr);
        fr.shards_written = 0u;
        fr.device_barrier = 0u;
        fr.reserved0 = 0u;
        rc = stfs_meta_volume_flush(volume, sync, &fr);
        if (rc != STFS_OK) {
            if (out != NULL) {
                *out = cres;
            }
            return rc; /* 提交已生效，但屏障失败：如实上抛（调用方据此判断持久性） */
        }
    }
    if (out != NULL) {
        *out = cres;
    }
    return STFS_OK;
}

/* H-37（task-20）：提交入口。改动集放 ctx->txn_edit（不再占栈：原帧 4880 B，其中 edit 4568 B）。
 * 重入（同一 ctx 上再次进入提交）如实返回 TXN_CONFLICT；返回前清零改动集并释放 busy，
 * 所有早返回/失败/提交后清理路径都经此唯一出口。 */
static stfs_status_t txn_commit_inner(stfs_handle_t volume, stfs_txn_id_t txn,
                                     uint32_t sync, stfs_seq_t *out_commit_seq,
                                     stfs_subject_t *affected, uint32_t *affected_count,
                                     stfs_meta_commit_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_edit_t *edit;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    ci = stfs_meta_ctx_i(ctx);
    if (ci->txn_edit_busy != 0u) {
        return STFS_ERR_TXN_CONFLICT;   /* 同一卷的提交不可重入（不覆盖在用的改动集） */
    }
    ci->txn_edit_busy = 1u;
    edit = &ci->txn_edit;
    rc = txn_commit_inner_edit(volume, ctx, txn, sync, out_commit_seq, affected, affected_count, out, edit);
    (void)memset(edit, 0, sizeof(*edit));
    ci->txn_edit_busy = 0u;
    return rc;
}

stfs_status_t stfs_meta_txn_abort(stfs_handle_t volume, stfs_txn_id_t txn)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (stfs_meta_ctx_i(ctx)->txn.id != txn) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_UNCERTAIN) {
        /* 不确定状态不能"回滚了事"：必须走恢复（否则可能丢已写的数据）。 */
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_COMMITTED) {
        /* 已提交事务不可回滚：槽里记的 new_cluster 此刻正是**活对象**（提交点已把它
         * 写进主体表/指针），落到下面的释放循环会把刚提交的对象簇归还分配器 ——
         * 下一次分配复用它就直接覆盖活元数据（静默损坏）。
         * 提交成功路径不清槽是为了保留"幂等重复提交"的诊断读数；因此拒绝必须在这里，
         * 释放循环只服务未提交失败路径（BEGUN 的 TIMEOUT 可重试仍照旧走提交，不走 abort）。 */
        return STFS_ERR_TXN_ABORTED;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == (uint32_t)STFS_META_TXN_BEGUN) {
        stfs_meta_ctx_i(ctx)->txn.state = (uint32_t)STFS_META_TXN_ABORTED;
        stfs_meta_ctx_i(ctx)->stats.txn_aborts += 1u;
        stfs_meta_ctx_i(ctx)->cache_epoch += 1u;   /* 中止：缓存条目不再被信任 */
        if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
        stfs_meta_ctx_i(ctx)->map_epoch += 1u;
    }
    /*
     * ★ 失败回收的**唯一释放点**：暂存槽里已分配（甚至已写盘）的新版本对象簇。
     *
     * 为什么必须在这里归还：提交路径（cow.c::edit_alloc_objects 的 A2a/A2b 与阶段 C）
     * 会在**分配后**才失败（写对象/组装镜像/日志桥/屏障/总账提交任一步）。那些对象
     * 此刻没有任何指针引用它们 —— 不归还在盘上就是永久失联的簇。
     * 实测缺口（2026-10-26 midfailure 用例）：注入"第 N 次分配失败"后
     * dalloc=7/dfreed=5（N=4）—— 差额正是这里漏掉的 2 簇。
     *
     * 为什么放在 abort 而不是 commit 的每个 return：重试路径要求"失败后不丢已分配的簇"
     * （commit 的可重试语义靠 txn_absorb_edit 把 new_cluster 回写槽里复用）。
     * 于是"确定放弃"这件事只发生在一处 = abort ⇒ 释放也只能在这一处，两个地方各写一遍
     * 必然漂移（本项目反复吃亏的"同一逻辑两处实现"）。
     *
     * 边界：UNCERTAIN 已在上方拒绝（可能已提交 ⇒ 释放会毁掉活数据）；
     *       可重试的 TIMEOUT 若调用方选择重试，走的不是 abort（槽里的簇继续复用）。
     */
    {
        uint32_t i;
        for (i = 0u; i < STFS_META_TXN_SLOTS; i++) {
            stfs_meta_txn_slot_t *s = &stfs_meta_ctx_i(ctx)->txn.slots[i];
            if (s->active != 0u && s->new_cluster != 0u && s->object_clusters != 0u) {
                (void)stfs_meta_object_free(ctx, s->new_cluster, s->object_clusters);
            }
        }
    }
    /* 暂存区内容就此作废：它从未被任何镜像或指针引用，故"回滚"就是丢掉它。 */
    memset(stfs_meta_ctx_i(ctx)->txn.slots, 0, sizeof(stfs_meta_ctx_i(ctx)->txn.slots));
    stfs_meta_ctx_i(ctx)->txn.slot_count = 0u;
    stfs_meta_ctx_i(ctx)->txn.staged_bytes = 0u;
    stfs_meta_ctx_i(ctx)->txn.touched_count = 0u;
    return STFS_OK;
}

stfs_status_t stfs_meta_txn_state(stfs_handle_t volume, uint32_t *out_state)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL || out_state == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    *out_state = stfs_meta_ctx_i(ctx)->txn.state;
    return STFS_OK;
}

/* 公开入口：包住 inner，只为把本次提交真实落盘的字节记进诊断计数器。 */
stfs_status_t stfs_meta_txn_commit(stfs_handle_t volume, stfs_txn_id_t txn,
                                   uint32_t sync, stfs_seq_t *out_commit_seq,
                                   stfs_subject_t *affected, uint32_t *affected_count,
                                   stfs_meta_commit_result_t *out)
{
    extern unsigned long long g_stfs_dbg_wb_commit;
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    unsigned long long wb0;
    stfs_status_t rc;

    wb0 = (ctx != NULL) ? (unsigned long long)ctx->storage.io_write_bytes : 0ull;
    rc = txn_commit_inner(volume, txn, sync, out_commit_seq, affected, affected_count, out);
    if (ctx != NULL) {
        g_stfs_dbg_wb_commit += (unsigned long long)ctx->storage.io_write_bytes - wb0;
    }
    return rc;
}
