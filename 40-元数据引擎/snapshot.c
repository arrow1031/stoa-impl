/*
 * snapshot.c — StFS 开发包 40（元数据引擎）：快照（CoW、快照树、克隆）
 * ============================================================================
 *
 * 快照是 **CoW**：创建时**不复制数据**，只冻结元数据视图（开发包 40 关键设计点 6）。
 * 条目里记下"快照时刻的元数据根对象"，此后所有改写走 CoW 落到新簇，
 * 旧簇因此对快照始终有效——这就是"空间增量 ≈ 元数据量"（AC-40.8）的来源。
 *
 * `parent` 构成快照树，用于批量销毁与空间核算：**销毁前必须无子节点**，
 * 否则一次销毁会静默让子快照的父子关系悬空。
 *
 * 快照**不是备份**（开发包 40 常见坑 5）：它在同一个卷上，卷级损坏会一起丢；
 * 本文件与 README 都不把它对外宣称为备份。
 *
 * 克隆两种模式（`stfs_clone_mode_t`）：
 *   - `FULL`：全量拷贝（每个对象写新簇）——"迁入时天然紧凑"（设计稿 §8.1）；
 *   - `COW`：**本版如实拒绝**（`STFS_ERR_NOT_SUPPORTED`）。共享 extent 需要按簇的
 *     引用计数，而 40/70 里没有这个机制（`git grep refcount` 零命中）——过去这里
 *     只把 subvol 的 root 指到快照的簇上、**不记账**，一旦任一方销毁就会双释放或
 *     让另一方悬空（静默损坏）。没有记账的共享就是泄漏/双释放的温床，故拒。
 *     归 F1.1b（引用计数落地后恢复）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"

/* ==========================================================================
 * 0. F1.1b：冻结视图的边回调（建快照 retain / 销毁快照 release 各一份）
 * ==========================================================================
 *
 * 为什么不是只记根：见 ledger.c `stfs_meta_refcount_walk_root` 的头注释——
 * 快照读得到的每一行、每个旧版本对象都是它经由冻结表引用的边；只记根会让
 * 活表一改就把那些旧对象减到 0 并回收（快照随即读到被复用的簇）。
 */

/* ==========================================================================
 * 1. 表访问
 * ========================================================================== */

int32_t stfs_meta_snapshot_find(const stfs_meta_context_t *ctx, stfs_snapshot_id_t id)
{
    uint32_t i;

    if (ctx == NULL) {
        return -1;
    }
    for (i = 0; i < stfs_meta_ctx_i(ctx)->snapshot_table.head.count; i++) {
        if (stfs_meta_ctx_i(ctx)->snapshot_table.entries[i].active != 0u &&
            stfs_meta_ctx_i(ctx)->snapshot_table.entries[i].id == id) {
            return (int32_t)i;
        }
    }
    return -1;
}

int32_t stfs_meta_table_free_slot_snapshot(const stfs_meta_context_t *ctx)
{
    uint32_t i;

    if (ctx == NULL) {
        return -1;
    }
    for (i = 0; i < stfs_meta_ctx_i(ctx)->snapshot_table.head.capacity; i++) {
        if (stfs_meta_ctx_i(ctx)->snapshot_table.entries[i].active == 0u) {
            return (int32_t)i;
        }
    }
    return -1;
}

stfs_status_t stfs_meta_snapshot_table_stage(stfs_meta_context_t *ctx,
                                             stfs_meta_edit_t *edit)
{
    stfs_meta_edit_object_t *o;

    if (stfs_meta_ctx_i(ctx)->snapshot_table.head.capacity == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (edit->object_count >= STFS_META_STAGE_SLOTS) {
        return STFS_ERR_TXN_TOO_LARGE;
    }
    stfs_meta_ctx_i(ctx)->snapshot_table.head.epoch += 1u;
    o = &edit->objects[edit->object_count];
    memset(o, 0, sizeof(*o));
    o->content = ctx->stage_memory + (size_t)STFS_META_STAGE_SLOT_SNAPSHOT *
                                         (size_t)stfs_meta_ctx_i(ctx)->stage_stride;
    o->content_bytes = stfs_meta_ctx_i(ctx)->stage_stride;
    o->mirror = (uint32_t)STFS_META_MIRROR_SNAPSHOT;
    o->ledger_field = (uint32_t)STFS_META_LFIELD_SNAPSHOT;
    o->subject_mode = (uint32_t)STFS_META_SUBJ_NONE;
    o->subject_index = -1;
    o->desc.kind = (uint32_t)STFS_META_OBJ_SNAPSHOT_TABLE;
    o->desc.id = 2u;
    o->desc.gen = stfs_meta_ctx_i(ctx)->snapshot_table.head.epoch;
    o->desc.epoch = stfs_meta_ctx_i(ctx)->snapshot_table.head.epoch;
    o->old_cluster = ctx->ledger.snapshot_table_cluster;
    o->old_clusters = ctx->ledger.snapshot_table_clusters;
    edit->object_count += 1u;
    edit->ledger_dirty = 1u;
    return STFS_OK;
}

/* ==========================================================================
 * 2. 创建 / 销毁 / 列举
 * ========================================================================== */

stfs_status_t stfs_meta_snapshot_create(stfs_handle_t volume, const char *name,
                                        stfs_subvol_id_t subvol, uint32_t writable,
                                        stfs_snapshot_id_t parent,
                                        stfs_snapshot_id_t *out_id,
                                        stfs_meta_snapshot_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_edit_t edit;
    stfs_meta_commit_result_t cres;
    stfs_meta_snapshot_entry_t saved;
    stfs_meta_snapshot_entry_t *e;
    int32_t slot;
    stfs_snapshot_id_t id;
    stfs_cluster_t retained_root;
    uint32_t retained_clusters;
    stfs_status_t rc;

    if (ctx == NULL || out_id == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★task-210：快照是**显式收口点** —— 先把待落的提交点组收掉（组关/空 ⇒ 零 I/O），
     * 再记 root_cluster（它记的是 ctx->ledger 的主体表根：组内待落的视图根必须已提交）。 */
    rc = stfs_meta_commit_group_close(volume);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED; /* 没有元数据表：先建表 */
    }
    rc = stfs_meta_check_name(name, STFS_META_NAME_BYTES);
    if (rc != STFS_OK) {
        return rc;
    }
    slot = stfs_meta_table_free_slot_snapshot(ctx);
    if (slot < 0) {
        return STFS_ERR_NO_SPACE; /* 快照表满：不静默覆盖旧快照 */
    }
    if (parent != 0u && stfs_meta_snapshot_find(ctx, parent) < 0) {
        return STFS_ERR_NOT_FOUND; /* 父快照不存在：树不悬空 */
    }
    if (writable > 1u) {
        return STFS_ERR_INVALID_ARG;
    }

    id = stfs_meta_ctx_i(ctx)->snapshot_table.head.next_id;
    if (id == 0u) {
        id = 1u;
    }
    if (id == UINT64_MAX) {
        return STFS_ERR_NO_SPACE; /* 再递增就回绕成 0 ⇒ 复用 1 号 id（拒绝哨兵值） */
    }
    e = &stfs_meta_ctx_i(ctx)->snapshot_table.entries[slot];
    saved = *e;
    memset(e, 0, sizeof(*e));
    e->id = id;
    e->parent = parent;
    e->subvol = subvol;
    e->created_ns = (uint64_t)stfs_meta_now_ns(ctx);
    e->epoch = ctx->ledger.epoch;
    /*
     * 冻结的是**元数据根**：记下当前主体表对象的位置。**不复制数据**——
     * 这正是"创建快照不复制数据"（AC-40.8）的实现方式。
     */
    e->root_cluster = ctx->ledger.subject_table_cluster;
    e->root_clusters = ctx->ledger.subject_table_clusters;
    e->writable = writable;
    e->active = 1u;
    {
        uint32_t nlen = 0u;

        while (name[nlen] != '\0') { nlen++; }   /* check_name 已保证 nlen < NAME_BYTES */
        memcpy(e->name, name, nlen);              /* 有界：只拷实际长度，不读源串之后 */
    }
    stfs_meta_ctx_i(ctx)->snapshot_table.head.next_id = id + 1u;
    if (stfs_meta_ctx_i(ctx)->snapshot_table.head.count <= (uint32_t)slot) {
        stfs_meta_ctx_i(ctx)->snapshot_table.head.count = (uint32_t)slot + 1u;
    }

    /*
     * F1.1b：快照条目根是一条**入边**（refs+1）——快照从此"持有"这一版主体表根。
     * 为什么要在提交**之前** retain：提交失败可以显式退回（下面失败分支），而"提交成功却没
     * retain"是危险方向（另一个持有者销毁时计数会提前归 0 ⇒ 提前释放）。
     */
    retained_root = e->root_cluster;
    retained_clusters = e->root_clusters;
    rc = stfs_meta_refcount_retain_root(ctx, retained_root, retained_clusters);
    if (rc != STFS_OK) {
        *e = saved;
        stfs_meta_ctx_i(ctx)->snapshot_table.head.next_id = id;
        return rc;
    }
    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit.ledger);
    edit.ledger.snapshot_count = ctx->ledger.snapshot_count + 1u;
    rc = stfs_meta_snapshot_table_stage(ctx, &edit);
    if (rc == STFS_OK) {
        rc = stfs_meta_subject_table_stage(ctx, &edit);
    }
    if (rc == STFS_OK) {
        /* 建/销快照是**整卷结构变更**：VOLUME 世代的合法递增场景（§6）。 */
        edit.bump_volume = 1u;
        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        rc = stfs_meta_edit_commit(ctx, &edit, &cres);
    }
    if (rc != STFS_OK) {
        *e = saved; /* 镜像回滚 */
        stfs_meta_ctx_i(ctx)->snapshot_table.head.next_id = id;
        /* 退回本次**新 retain** 的冻结树：saved 是空闲槽（根为 0），释放它等于漏掉
         * 新边；若槽曾复用，更会误减旧槽的边。 */
        (void)stfs_meta_refcount_release_root(ctx, retained_root, retained_clusters);
        return rc;
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->copied_bytes = 0u; /* 恒 0：创建快照不复制数据 */
        out->metadata_bytes = (uint32_t)sizeof(stfs_meta_snapshot_table_t);
        out->clusters_allocated = cres.clusters_allocated;
        out->id = id;
        out->parent = parent;
        out->root_cluster = e->root_cluster;
        out->root_clusters = e->root_clusters;
        out->writable = writable;
    }
    *out_id = id;
    return STFS_OK;
}

stfs_status_t stfs_meta_snapshot_destroy(stfs_handle_t volume, stfs_snapshot_id_t id)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_edit_t edit;
    stfs_meta_commit_result_t cres;
    stfs_meta_snapshot_entry_t saved;
    stfs_meta_snapshot_entry_t *e;
    int32_t slot, i;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★task-210：快照销毁 = 显式收口点（先收待落提交点组；空/关 ⇒ 零 I/O）。 */
    rc = stfs_meta_commit_group_close(volume);
    if (rc != STFS_OK) {
        return rc;
    }
    slot = stfs_meta_snapshot_find(ctx, id);
    if (slot < 0) {
        return STFS_ERR_NOT_FOUND;
    }
    /* 有子节点就不许销毁：否则子快照的父子关系会静默悬空。 */
    for (i = 0; i < (int32_t)stfs_meta_ctx_i(ctx)->snapshot_table.head.count; i++) {
        const stfs_meta_snapshot_entry_t *c = &stfs_meta_ctx_i(ctx)->snapshot_table.entries[i];

        if (c->active != 0u && c->parent == id) {
            return STFS_ERR_DIR_NOT_EMPTY;
        }
    }
    e = &stfs_meta_ctx_i(ctx)->snapshot_table.entries[(uint32_t)slot];
    saved = *e;
    memset(e, 0, sizeof(*e)); /* 槽位复用：active = 0 */

    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit.ledger);
    edit.ledger.snapshot_count =
        (ctx->ledger.snapshot_count > 0u) ? (ctx->ledger.snapshot_count - 1u) : 0u;
    rc = stfs_meta_snapshot_table_stage(ctx, &edit);
    if (rc == STFS_OK) {
        rc = stfs_meta_subject_table_stage(ctx, &edit);
    }
    if (rc == STFS_OK) {
        edit.bump_volume = 1u;
        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        rc = stfs_meta_edit_commit(ctx, &edit, &cres);
    }
    if (rc != STFS_OK) {
        stfs_meta_ctx_i(ctx)->snapshot_table.entries[(uint32_t)slot] = saved;
        return rc;
    }
    /*
     * F1.1b：销毁快照 = 释放**它那一条入边**。refs 归 0 才真回收（级联的第一层：这一版主体表根）；
     * 仍有人引用（活动根 / 别的快照 / COW 克隆）⇒ 只减计数，一个簇都不放。
     * 开关关着 ⇒ 保持改前的口径（只登记孤儿，交包 70）。
     */
    if (saved.root_cluster != 0u && saved.root_clusters != 0u) {
        if (stfs_meta_refcount_enabled(ctx) != 0u) {
            /* 快照自身那条边**无条件**释放（哪怕它恰好等于当前活动根：活动根自己持边，
             * 跳过这里会把快照边留在计数表里，冻结树永久 +1）。 */
            rc = stfs_meta_refcount_release_root(ctx, saved.root_cluster, saved.root_clusters);
            if (rc != STFS_OK) {
                return rc;
            }
        } else if (saved.root_cluster != ctx->ledger.subject_table_cluster) {
            /* 无计数时唯一能判的是活动根仍在用：不把活动根登记成孤儿。 */
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += saved.root_clusters;
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_snapshot_list(stfs_handle_t volume, stfs_snapshot_id_t *ids,
                                      uint32_t *count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t i, need = 0u, written = 0u;

    if (ctx == NULL || count == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    for (i = 0; i < stfs_meta_ctx_i(ctx)->snapshot_table.head.count; i++) {
        if (stfs_meta_ctx_i(ctx)->snapshot_table.entries[i].active != 0u) {
            need += 1u;
        }
    }
    if (ids == NULL || *count < need) {
        *count = need;
        return (ids == NULL) ? STFS_OK : STFS_ERR_BUFFER_TOO_SMALL;
    }
    for (i = 0; i < stfs_meta_ctx_i(ctx)->snapshot_table.head.count; i++) {
        if (stfs_meta_ctx_i(ctx)->snapshot_table.entries[i].active != 0u) {
            ids[written] = stfs_meta_ctx_i(ctx)->snapshot_table.entries[i].id;
            written += 1u;
        }
    }
    *count = written;
    return STFS_OK;
}

stfs_status_t stfs_meta_snapshot_info(stfs_handle_t volume, stfs_snapshot_id_t id,
                                      stfs_meta_snapshot_entry_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    int32_t slot;

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    slot = stfs_meta_snapshot_find(ctx, id);
    if (slot < 0) {
        return STFS_ERR_NOT_FOUND;
    }
    *out = stfs_meta_ctx_i(ctx)->snapshot_table.entries[(uint32_t)slot];
    return STFS_OK;
}

/* ==========================================================================
 * 3. 克隆（FULL / COW）
 * ========================================================================== */

stfs_status_t stfs_meta_snapshot_clone(stfs_handle_t volume, stfs_snapshot_id_t source,
                                       const char *target_subvol, uint32_t mode,
                                       stfs_progress_t *out_progress,
                                       stfs_meta_clone_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_edit_t edit;
    stfs_meta_commit_result_t cres;
    stfs_meta_snapshot_entry_t snap;
    stfs_meta_subvol_entry_t *sv;
    int32_t sslot, vslot;
    stfs_subvol_id_t subvol_id;
    stfs_cluster_t new_root = 0;
    uint32_t copied = 0u;
    stfs_cluster_t held_root = 0;
    uint32_t held_clusters = 0u;
    uint32_t held_kind = 0u; /* 1 = COW 整棵冻结视图根边；2 = FULL 新根的单条 extent 边 */
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★task-210：快照克隆（建子卷）= 显式收口点：先收待落提交点组（空/关 ⇒ 零 I/O）。 */
    rc = stfs_meta_commit_group_close(volume);
    if (rc != STFS_OK) {
        return rc;
    }
    if (mode != (uint32_t)STFS_CLONE_FULL && mode != (uint32_t)STFS_CLONE_COW) {
        return STFS_ERR_INVALID_ARG;
    }
    if (mode == (uint32_t)STFS_CLONE_COW && stfs_meta_refcount_enabled(ctx) == 0u) {
        /*
         * 共享 extent 必须记账：没有引用计数就**如实拒绝**（拒绝在任何状态改动之前，
         * 失败不留半个子卷）——这是 F1.1a 的既有口径，今天仍然成立。
         * 开关打开后（F1.1b）走下面的 COW 分支：只给根加一条入边、0 簇分配。
         */
        return STFS_ERR_NOT_SUPPORTED;
    }
    rc = stfs_meta_check_name(target_subvol, STFS_META_NAME_BYTES);
    if (rc != STFS_OK) {
        return rc;
    }
    sslot = stfs_meta_snapshot_find(ctx, source);
    if (sslot < 0) {
        return STFS_ERR_NOT_FOUND;
    }
    snap = stfs_meta_ctx_i(ctx)->snapshot_table.entries[(uint32_t)sslot];
    vslot = stfs_meta_table_free_slot_subvol(ctx);
    if (vslot < 0) {
        return STFS_ERR_NO_SPACE;
    }
    subvol_id = stfs_meta_ctx_i(ctx)->subvol_table.head.next_id;
    if (subvol_id == 0u) {
        subvol_id = 1u;
    }
    if (subvol_id == UINT64_MAX) {
        return STFS_ERR_NO_SPACE; /* 再递增就回绕成 0 ⇒ 复用 1 号 id（拒绝哨兵值） */
    }

    if (mode == (uint32_t)STFS_CLONE_COW) {
        /*
         * COW 克隆：**不复制任何簇**。新子卷的根直接指向快照冻结的那一版主体表根，
         * 并为这条新入边 retain +1；此后任何一方改写都会走 CoW（旧根对双方仍然有效），
         * 销毁任意一方只释放自己那一条边 —— 归 0 才真回收。
         */
        new_root = snap.root_cluster;
        copied = 0u;
        /* 克隆共享的是**整棵冻结视图**（不只根），所以按整棵树 retain（与建快照同一口径）。 */
        rc = stfs_meta_refcount_retain_root(ctx, snap.root_cluster, snap.root_clusters);
        if (rc != STFS_OK) {
            return rc;
        }
        held_root = snap.root_cluster;
        held_clusters = snap.root_clusters;
        held_kind = 1u;
    } else {
         /* FULL 克隆：全量拷贝快照的元数据根对象到新簇（不共享）。 */
        stfs_meta_object_head_t head;
        const uint8_t *payload = NULL;

        if (snap.root_cluster != 0u && snap.root_clusters != 0u) {
            rc = stfs_meta_object_load(ctx, snap.root_cluster, snap.root_clusters, 0u,
                                       &head, &payload);
            if (rc != STFS_OK) {
                return rc;
            }
            rc = stfs_meta_alloc_clusters(ctx, snap.root_clusters,
                                          (uint32_t)STFS_ST_PURPOSE_NORMAL, &new_root);
            if (rc != STFS_OK) {
                return rc;
            }
            stfs_meta_ctx_i(ctx)->stats.clusters_allocated += snap.root_clusters;
            /* 内容仍在 obj_scratch 里；按簇整体拷贝到新位置。 */
            rc = stfs_meta_object_write_prepared(ctx, new_root, snap.root_clusters,
                                                 ctx->obj_scratch);
            if (rc != STFS_OK) {
                (void)stfs_meta_object_free(ctx, new_root, snap.root_clusters);
                return rc;
            }
             copied = snap.root_clusters;
            /* FULL 的全量拷贝根是**新 extent**（不在提交的改动集里）⇒ 手工 retain 一条边，
             * 否则销毁这个子卷时就会 release 一条从未 retain 的边（UNDERFLOW）。 */
            rc = stfs_meta_refcount_retain_edge(ctx, new_root, copied);
            if (rc != STFS_OK) {
                (void)stfs_meta_object_free(ctx, new_root, copied);
                return rc;
            }
            held_root = new_root;
            held_clusters = copied;
            held_kind = 2u;
         }
     }

    sv = &stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)vslot];
    memset(sv, 0, sizeof(*sv));
    sv->id = subvol_id;
    sv->parent = snap.subvol;
    sv->created_ns = (uint64_t)stfs_meta_now_ns(ctx);
     sv->root_cluster = new_root;
    /* COW：根簇数必须与快照条目一致（copied 是 0，它表示"没有复制任何簇"，不是"没有根"）。 */
    sv->root_clusters = (mode == (uint32_t)STFS_CLONE_COW) ? snap.root_clusters : copied;
    sv->active = 1u;
    sv->epoch = ctx->ledger.epoch;
    {
        uint32_t nlen = 0u;
        while (target_subvol[nlen] != '\0') { nlen++; } /* already checked above */
        memcpy(sv->name, target_subvol, nlen); /* zeroed tail; never read past source NUL */
    }
    stfs_meta_ctx_i(ctx)->subvol_table.head.next_id = subvol_id + 1u;
    if (stfs_meta_ctx_i(ctx)->subvol_table.head.count <= (uint32_t)vslot) {
        stfs_meta_ctx_i(ctx)->subvol_table.head.count = (uint32_t)vslot + 1u;
    }

    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit.ledger);
    edit.ledger.subvol_count = ctx->ledger.subvol_count + 1u;
    rc = stfs_meta_subvol_table_stage(ctx, &edit);
    if (rc == STFS_OK) {
        edit.bump_volume = 1u;
        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        rc = stfs_meta_edit_commit(ctx, &edit, &cres);
    }
    if (rc != STFS_OK) {
        /* 回滚的顺序：先清槽（memset 之后 sv 不再能告诉我们是哪条边），再按
         * 捕获点释放本次已登记的边。COW 是整棵冻结视图的根边；FULL 是新根单条
         * extent 边（refcount 关着时 retain 是空操作 ⇒ 只归还新簇，不 release）。 */
        memset(sv, 0, sizeof(*sv));
        stfs_meta_ctx_i(ctx)->subvol_table.head.next_id = subvol_id;
        if (held_root != 0u && held_clusters != 0u) {
            if (held_kind == 1u) {
                (void)stfs_meta_refcount_release_root(ctx, held_root, held_clusters);
            } else if (stfs_meta_refcount_enabled(ctx) != 0u) {
                uint32_t refs = 1u;
                stfs_status_t rrc = stfs_meta_refcount_release_edge(ctx, held_root, held_clusters,
                                                                    &refs);
                if (rrc == STFS_OK && refs == 0u) {
                    (void)stfs_meta_object_free(ctx, held_root, held_clusters);
                    (void)stfs_meta_refc_reap(&stfs_meta_ctx_i(ctx)->refcount, held_root,
                                              held_clusters);
                }
            } else {
                (void)stfs_meta_object_free(ctx, held_root, held_clusters);
            }
        }
        return rc;
    }
    if (out_progress != NULL) {
        out_progress->struct_size = (uint32_t)sizeof(*out_progress);
        out_progress->basis_points = 10000u; /* 已完成 */
        out_progress->done_items = copied;
        out_progress->total_items = copied;
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->mode = mode;
        out->shared_clusters = (mode == (uint32_t)STFS_CLONE_COW) ? snap.root_clusters : 0u;
        /* COW：copied = 0、shared = 根簇数（"空间增量 ≈ 0" 的读数面）；FULL 反之。 */
        out->copied_clusters = copied;
        out->copied_bytes = (uint64_t)copied * ctx->ledger.cluster_size;
        /* 本次操作的总分配量 = FULL 拷贝的数据簇 + 子卷表对象。 */
        out->clusters_allocated = cres.clusters_allocated + copied;
        out->subvol = subvol_id;
        out->source_subvol = snap.subvol;
    }
    return STFS_OK;
}
