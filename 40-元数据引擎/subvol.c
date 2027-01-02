/*
 * subvol.c — StFS 开发包 40（元数据引擎）：子卷（独立命名空间）
 * ============================================================================
 *
 * 子卷是**独立命名空间**：它有自己的元数据根对象，快照可以归属于某个子卷
 * （`stfs_meta_snapshot_entry_t::subvol`）。因此：
 *   - 销毁子卷前必须确认**没有活跃快照**仍归属它，否则销毁会让快照的归属悬空；
 *   - 子卷的元数据根与快照表的"根"用的是同一个概念（元数据根对象），
 *     于是"快照 → 克隆成子卷"（`FULL` / `COW`）不需要第二套结构。
 *
 * 与快照的分工（避免重复实现）：**创建/销毁子卷本身不复制数据**；
 * 需要复制数据的是 `snapshot_clone(FULL)`（在 snapshot.c）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"

/* ==========================================================================
 * 1. 表访问
 * ========================================================================== */

int32_t stfs_meta_subvol_find(const stfs_meta_context_t *ctx, stfs_subvol_id_t id)
{
    uint32_t i;

    if (ctx == NULL) {
        return -1;
    }
    for (i = 0; i < stfs_meta_ctx_i(ctx)->subvol_table.head.count; i++) {
        if (stfs_meta_ctx_i(ctx)->subvol_table.entries[i].active != 0u &&
            stfs_meta_ctx_i(ctx)->subvol_table.entries[i].id == id) {
            return (int32_t)i;
        }
    }
    return -1;
}

int32_t stfs_meta_table_free_slot_subvol(const stfs_meta_context_t *ctx)
{
    uint32_t i;

    if (ctx == NULL) {
        return -1;
    }
    for (i = 0; i < stfs_meta_ctx_i(ctx)->subvol_table.head.capacity; i++) {
        if (stfs_meta_ctx_i(ctx)->subvol_table.entries[i].active == 0u) {
            return (int32_t)i;
        }
    }
    return -1;
}

stfs_status_t stfs_meta_subvol_table_stage(stfs_meta_context_t *ctx,
                                           stfs_meta_edit_t *edit)
{
    stfs_meta_edit_object_t *o;

    if (stfs_meta_ctx_i(ctx)->subvol_table.head.capacity == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (edit->object_count >= STFS_META_STAGE_SLOTS) {
        return STFS_ERR_TXN_TOO_LARGE;
    }
    stfs_meta_ctx_i(ctx)->subvol_table.head.epoch += 1u;
    o = &edit->objects[edit->object_count];
    memset(o, 0, sizeof(*o));
    o->content = ctx->stage_memory + (size_t)STFS_META_STAGE_SLOT_SUBVOL *
                                         (size_t)stfs_meta_ctx_i(ctx)->stage_stride;
    o->content_bytes = stfs_meta_ctx_i(ctx)->stage_stride;
    o->mirror = (uint32_t)STFS_META_MIRROR_SUBVOL;
    o->ledger_field = (uint32_t)STFS_META_LFIELD_SUBVOL;
    o->subject_mode = (uint32_t)STFS_META_SUBJ_NONE;
    o->subject_index = -1;
    o->desc.kind = (uint32_t)STFS_META_OBJ_SUBVOL_TABLE;
    o->desc.id = 3u;
    o->desc.gen = stfs_meta_ctx_i(ctx)->subvol_table.head.epoch;
    o->desc.epoch = stfs_meta_ctx_i(ctx)->subvol_table.head.epoch;
    o->old_cluster = ctx->ledger.subvol_table_cluster;
    o->old_clusters = ctx->ledger.subvol_table_clusters;
    edit->object_count += 1u;
    edit->ledger_dirty = 1u;
    return STFS_OK;
}

/* ==========================================================================
 * 2. 创建 / 销毁 / 列举
 * ========================================================================== */

stfs_status_t stfs_meta_subvol_create(stfs_handle_t volume, const char *name,
                                      stfs_subvol_id_t parent,
                                      stfs_subvol_id_t *out_id,
                                      stfs_meta_subvol_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_edit_t edit;
    stfs_meta_commit_result_t cres;
    stfs_meta_subvol_entry_t saved;
    stfs_meta_subvol_entry_t *sv;
    int32_t slot;
    stfs_subvol_id_t id;
    stfs_status_t rc;

    if (ctx == NULL || out_id == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★task-210：子卷创建 = 显式收口点（结构变更）：先收待落提交点组（空/关 ⇒ 零 I/O）。 */
    rc = stfs_meta_commit_group_close(volume);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    rc = stfs_meta_check_name(name, STFS_META_NAME_BYTES);
    if (rc != STFS_OK) {
        return rc;
    }
    slot = stfs_meta_table_free_slot_subvol(ctx);
    if (slot < 0) {
        return STFS_ERR_NO_SPACE;
    }
    if (parent != 0u && stfs_meta_subvol_find(ctx, parent) < 0) {
        return STFS_ERR_NOT_FOUND; /* 父身份必须存在（不造悬空父子关系） */
    }
    id = stfs_meta_ctx_i(ctx)->subvol_table.head.next_id;
    if (id == 0u) {
        id = 1u;
    }
    if (id == UINT64_MAX) {
        return STFS_ERR_NO_SPACE; /* 再递增就回绕成 0 ⇒ 复用 1 号 id（拒绝哨兵值） */
    }
    sv = &stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)slot];
    saved = *sv;
    memset(sv, 0, sizeof(*sv));
    sv->id = id;
    sv->parent = parent;
    sv->created_ns = (uint64_t)stfs_meta_now_ns(ctx);
    /*
     * 新建子卷**不复制数据**：它的元数据根暂时为空（0），首次写入时按 CoW 建立。
     * 需要"带内容"的子卷走 snapshot_clone（FULL / COW）。
     */
    sv->root_cluster = 0u;
    sv->root_clusters = 0u;
    sv->active = 1u;
    sv->epoch = ctx->ledger.epoch;
    {
        uint32_t nlen = 0u;

        while (name[nlen] != '\0') { nlen++; }
        memcpy(sv->name, name, nlen);             /* 有界：只拷实际长度，不读源串之后 */
    }
    stfs_meta_ctx_i(ctx)->subvol_table.head.next_id = id + 1u;
    if (stfs_meta_ctx_i(ctx)->subvol_table.head.count <= (uint32_t)slot) {
        stfs_meta_ctx_i(ctx)->subvol_table.head.count = (uint32_t)slot + 1u;
    }

    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit.ledger);
    edit.ledger.subvol_count = ctx->ledger.subvol_count + 1u;
    rc = stfs_meta_subvol_table_stage(ctx, &edit);
    if (rc == STFS_OK) {
        edit.bump_volume = 1u; /* 整卷结构变更 */
        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        rc = stfs_meta_edit_commit(ctx, &edit, &cres);
    }
    if (rc != STFS_OK) {
        *sv = saved;
        stfs_meta_ctx_i(ctx)->subvol_table.head.next_id = id;
        return rc;
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->copied_clusters = 0u; /* 不复制数据 */
        out->metadata_bytes = (uint32_t)sizeof(stfs_meta_subvol_table_t);
        out->id = id;
        out->parent = parent;
        out->root_cluster = 0u;
    }
    *out_id = id;
    return STFS_OK;
}

stfs_status_t stfs_meta_subvol_destroy(stfs_handle_t volume, stfs_subvol_id_t id)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_edit_t edit;
    stfs_meta_commit_result_t cres;
    stfs_meta_subvol_entry_t saved;
    stfs_meta_subvol_entry_t *sv;
    int32_t slot, i;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★task-210：子卷销毁 = 显式收口点（结构变更）：先收待落提交点组（空/关 ⇒ 零 I/O）。 */
    rc = stfs_meta_commit_group_close(volume);
    if (rc != STFS_OK) {
        return rc;
    }
    slot = stfs_meta_subvol_find(ctx, id);
    if (slot < 0) {
        return STFS_ERR_NOT_FOUND;
    }
    /* 归属该子卷的快照必须先销毁（否则快照的归属会悬空）。 */
    for (i = 0; i < (int32_t)stfs_meta_ctx_i(ctx)->snapshot_table.head.count; i++) {
        const stfs_meta_snapshot_entry_t *s = &stfs_meta_ctx_i(ctx)->snapshot_table.entries[i];

        if (s->active != 0u && s->subvol == id) {
            return STFS_ERR_IS_CONTAINED;
        }
    }
    /* 子子卷同理：层级不能出现悬空父身份。 */
    for (i = 0; i < (int32_t)stfs_meta_ctx_i(ctx)->subvol_table.head.count; i++) {
        const stfs_meta_subvol_entry_t *c = &stfs_meta_ctx_i(ctx)->subvol_table.entries[i];

        if (c->active != 0u && c->parent == id) {
            return STFS_ERR_DIR_NOT_EMPTY;
        }
    }
    sv = &stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)slot];
    saved = *sv;
    memset(sv, 0, sizeof(*sv));

    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit.ledger);
    edit.ledger.subvol_count =
        (ctx->ledger.subvol_count > 0u) ? (ctx->ledger.subvol_count - 1u) : 0u;
    rc = stfs_meta_subvol_table_stage(ctx, &edit);
    if (rc == STFS_OK) {
        edit.bump_volume = 1u;
        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        rc = stfs_meta_edit_commit(ctx, &edit, &cres);
    }
    if (rc != STFS_OK) {
        stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)slot] = saved;
        return rc;
    }
    if (saved.root_clusters != 0u) {
        if (stfs_meta_refcount_enabled(ctx) != 0u) {
            /* F1.1b：销毁子卷 = 释放它那整棵视图的边；归 0 的才真回收（与销毁快照同口径）。 */
            rc = stfs_meta_refcount_release_root(ctx, saved.root_cluster, saved.root_clusters);
            if (rc != STFS_OK) {
                return rc;
            }
        } else {
            /* 子卷元数据根：回收引用计数归包 70，本层只登记孤儿。 */
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += saved.root_clusters;
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_subvol_list(stfs_handle_t volume, stfs_subvol_id_t *ids,
                                    uint32_t *count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t i, need = 0u, written = 0u;

    if (ctx == NULL || count == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    for (i = 0; i < stfs_meta_ctx_i(ctx)->subvol_table.head.count; i++) {
        if (stfs_meta_ctx_i(ctx)->subvol_table.entries[i].active != 0u) {
            need += 1u;
        }
    }
    if (ids == NULL || *count < need) {
        *count = need;
        return (ids == NULL) ? STFS_OK : STFS_ERR_BUFFER_TOO_SMALL;
    }
    for (i = 0; i < stfs_meta_ctx_i(ctx)->subvol_table.head.count; i++) {
        if (stfs_meta_ctx_i(ctx)->subvol_table.entries[i].active != 0u) {
            ids[written] = stfs_meta_ctx_i(ctx)->subvol_table.entries[i].id;
            written += 1u;
        }
    }
    *count = written;
    return STFS_OK;
}
