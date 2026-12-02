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
 *   - `COW`：共享 extent（不写数据簇，只记引用）。
 * 二者的空间行为在同一个接口上**可对照**：AC-40.8 用 COW 克隆 ≈ 0 数据簇、
 * FULL 克隆 = 全量簇数来钉住"快照不复制数据"这条语义。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"

/* ==========================================================================
 * 1. 表访问
 * ========================================================================== */

int32_t stfs_meta_snapshot_find(const stfs_meta_context_t *ctx, stfs_snapshot_id_t id)
{
    uint32_t i;

    if (ctx == NULL) {
        return -1;
    }
    for (i = 0; i < ctx->snapshot_table.head.count; i++) {
        if (ctx->snapshot_table.entries[i].active != 0u &&
            ctx->snapshot_table.entries[i].id == id) {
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
    for (i = 0; i < ctx->snapshot_table.head.capacity; i++) {
        if (ctx->snapshot_table.entries[i].active == 0u) {
            return (int32_t)i;
        }
    }
    return -1;
}

stfs_status_t stfs_meta_snapshot_table_stage(stfs_meta_context_t *ctx,
                                             stfs_meta_edit_t *edit)
{
    stfs_meta_edit_object_t *o;

    if (ctx->snapshot_table.head.capacity == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (edit->object_count >= STFS_META_STAGE_SLOTS) {
        return STFS_ERR_TXN_TOO_LARGE;
    }
    ctx->snapshot_table.head.epoch += 1u;
    o = &edit->objects[edit->object_count];
    memset(o, 0, sizeof(*o));
    o->content = ctx->stage_memory + (size_t)STFS_META_STAGE_SLOT_SNAPSHOT *
                                         (size_t)ctx->stage_stride;
    o->content_bytes = ctx->stage_stride;
    o->mirror = (uint32_t)STFS_META_MIRROR_SNAPSHOT;
    o->ledger_field = (uint32_t)STFS_META_LFIELD_SNAPSHOT;
    o->subject_mode = (uint32_t)STFS_META_SUBJ_NONE;
    o->subject_index = -1;
    o->desc.kind = (uint32_t)STFS_META_OBJ_SNAPSHOT_TABLE;
    o->desc.id = 2u;
    o->desc.gen = ctx->snapshot_table.head.epoch;
    o->desc.epoch = ctx->snapshot_table.head.epoch;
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
    stfs_status_t rc;

    if (ctx == NULL || out_id == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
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

    id = ctx->snapshot_table.head.next_id;
    if (id == 0u) {
        id = 1u;
    }
    e = &ctx->snapshot_table.entries[slot];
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
    ctx->snapshot_table.head.next_id = id + 1u;
    if (ctx->snapshot_table.head.count <= (uint32_t)slot) {
        ctx->snapshot_table.head.count = (uint32_t)slot + 1u;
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
        ctx->snapshot_table.head.next_id = id;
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
    slot = stfs_meta_snapshot_find(ctx, id);
    if (slot < 0) {
        return STFS_ERR_NOT_FOUND;
    }
    /* 有子节点就不许销毁：否则子快照的父子关系会静默悬空。 */
    for (i = 0; i < (int32_t)ctx->snapshot_table.head.count; i++) {
        const stfs_meta_snapshot_entry_t *c = &ctx->snapshot_table.entries[i];

        if (c->active != 0u && c->parent == id) {
            return STFS_ERR_DIR_NOT_EMPTY;
        }
    }
    e = &ctx->snapshot_table.entries[(uint32_t)slot];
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
        ctx->snapshot_table.entries[(uint32_t)slot] = saved;
        return rc;
    }
    /* 快照记录的元数据根对象若已无引用，交由包 70 的回收路径（本层只报孤儿）。 */
    if (saved.root_cluster != 0u && saved.root_clusters != 0u &&
        saved.root_cluster != ctx->ledger.subject_table_cluster) {
        ctx->stats.orphan_clusters += saved.root_clusters;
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
    for (i = 0; i < ctx->snapshot_table.head.count; i++) {
        if (ctx->snapshot_table.entries[i].active != 0u) {
            need += 1u;
        }
    }
    if (ids == NULL || *count < need) {
        *count = need;
        return (ids == NULL) ? STFS_OK : STFS_ERR_BUFFER_TOO_SMALL;
    }
    for (i = 0; i < ctx->snapshot_table.head.count; i++) {
        if (ctx->snapshot_table.entries[i].active != 0u) {
            ids[written] = ctx->snapshot_table.entries[i].id;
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
    slot = stfs_meta_snapshot_find(ctx, id);
    if (slot < 0) {
        return STFS_ERR_NOT_FOUND;
    }
    *out = ctx->snapshot_table.entries[(uint32_t)slot];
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
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (mode != (uint32_t)STFS_CLONE_FULL && mode != (uint32_t)STFS_CLONE_COW) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_check_name(target_subvol, STFS_META_NAME_BYTES);
    if (rc != STFS_OK) {
        return rc;
    }
    sslot = stfs_meta_snapshot_find(ctx, source);
    if (sslot < 0) {
        return STFS_ERR_NOT_FOUND;
    }
    snap = ctx->snapshot_table.entries[(uint32_t)sslot];
    vslot = stfs_meta_table_free_slot_subvol(ctx);
    if (vslot < 0) {
        return STFS_ERR_NO_SPACE;
    }
    subvol_id = ctx->subvol_table.head.next_id;
    if (subvol_id == 0u) {
        subvol_id = 1u;
    }

    if (mode == (uint32_t)STFS_CLONE_COW) {
        /*
         * COW 克隆：**共享** extent——不写任何数据簇，只记引用（空间增量 ≈ 0）。
         * 与"快照创建不复制数据"同一条语义。
         */
        new_root = snap.root_cluster;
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
            ctx->stats.clusters_allocated += snap.root_clusters;
            /* 内容仍在 obj_scratch 里；按簇整体拷贝到新位置。 */
            rc = stfs_meta_object_write_prepared(ctx, new_root, snap.root_clusters,
                                                 ctx->obj_scratch);
            if (rc != STFS_OK) {
                return rc;
            }
            copied = snap.root_clusters;
        }
    }

    sv = &ctx->subvol_table.entries[(uint32_t)vslot];
    memset(sv, 0, sizeof(*sv));
    sv->id = subvol_id;
    sv->parent = snap.subvol;
    sv->created_ns = (uint64_t)stfs_meta_now_ns(ctx);
    sv->root_cluster = new_root;
    sv->root_clusters = (mode == (uint32_t)STFS_CLONE_COW) ? snap.root_clusters : copied;
    sv->active = 1u;
    sv->epoch = ctx->ledger.epoch;
    {
        uint32_t nlen = 0u;
        while (target_subvol[nlen] != '\0') { nlen++; } /* already checked above */
        memcpy(sv->name, target_subvol, nlen); /* zeroed tail; never read past source NUL */
    }
    ctx->subvol_table.head.next_id = subvol_id + 1u;
    if (ctx->subvol_table.head.count <= (uint32_t)vslot) {
        ctx->subvol_table.head.count = (uint32_t)vslot + 1u;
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
        memset(sv, 0, sizeof(*sv));
        ctx->subvol_table.head.next_id = subvol_id;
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
        out->shared_clusters =
            (mode == (uint32_t)STFS_CLONE_COW) ? snap.root_clusters : 0u;
        out->copied_clusters = copied;
        out->copied_bytes = (uint64_t)copied * ctx->ledger.cluster_size;
        /* 本次操作的总分配量 = FULL 拷贝的数据簇 + 子卷表对象。 */
        out->clusters_allocated = cres.clusters_allocated + copied;
        out->subvol = subvol_id;
        out->source_subvol = snap.subvol;
    }
    return STFS_OK;
}
