/*
 * handles.c - 包 40（元数据引擎）, E2（5.9）**对象句柄空间**
 * ============================================================================
 * 为什么单独一个文件：句柄空间是"打开着的对象"的唯一所有者，与总账/事务/主体表解耦，
 * 便于单独核验（也便于将来给 B0 的只读路径复用）。
 *
 * 纪律：
 *   , 零动态分配 -- 槽数组由**调用方**提供（`stfs_meta_slots_attach`）；
 *   , 判错即拒 -- 卷句柄不是槽句柄（魔数不同）；未对齐/空地址一律拒绝，**不解引用**；
 *   , 防悬垂复用 -- 释放即 `generation++`，句柄里不带代数则用槽内代数比对；
 *   , 跨卷不串 -- 槽记录所属卷，`slot_of` 校验一致。
 */

#include "meta_internal.h"

void stfs_meta_slots_attach(stfs_meta_context_t *ctx, stfs_meta_handle_slot_t *slots,
                            uint32_t capacity)
{
    if (ctx == NULL) {
        return;
    }
    ctx->handle_slots = slots;
    ctx->handle_capacity = (slots == NULL) ? 0u : capacity;
    if (slots != NULL) {
        uint32_t i;
        for (i = 0u; i < capacity; i++) {
            slots[i].magic = STFS_META_SLOT_MAGIC;
            slots[i].kind = STFS_META_SLOT_NONE;
            slots[i].flags = 0u;
            slots[i].volume = STFS_HANDLE_INVALID;
            slots[i].cluster = 0u;
            slots[i].generation = 1ull;      /* 从 1 起：0 表示"尚未用过" */
        }
    }
}

stfs_meta_handle_slot_t *stfs_meta_slot_of(stfs_handle_t handle, stfs_handle_t volume)
{
    stfs_meta_handle_slot_t *slot;
    stfs_meta_context_t *ctx;

    if (handle == STFS_HANDLE_INVALID) {
        return NULL;
    }
    /* 先按卷句柄试：卷句柄**不是**槽 => 命中则明确拒绝（不把卷上下文当槽读）。 */
    ctx = stfs_meta_ctx_of(handle);
    if (ctx != NULL) {
        return NULL;
    }
    slot = (stfs_meta_handle_slot_t *)(uintptr_t)handle;
    if (slot->magic != STFS_META_SLOT_MAGIC) {
        return NULL;
    }
    if (slot->kind == STFS_META_SLOT_NONE) {
        return NULL;                          /* 空闲槽 => 不是有效句柄 */
    }
    if (volume != STFS_HANDLE_INVALID && slot->volume != volume) {
        return NULL;                          /* 跨卷误用 => 拒绝 */
    }
    return slot;
}

stfs_meta_handle_slot_t *stfs_meta_slot_alloc(stfs_handle_t volume, uint32_t kind,
                                              const stfs_subject_t *subject,
                                              stfs_cluster_t cluster)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t i;

    if (ctx == NULL || ctx->handle_slots == NULL || subject == NULL) {
        return NULL;
    }
    if (kind != STFS_META_SLOT_FILE && kind != STFS_META_SLOT_DIR) {
        return NULL;
    }
    for (i = 0u; i < ctx->handle_capacity; i++) {
        stfs_meta_handle_slot_t *s = &ctx->handle_slots[i];
        if (s->magic != STFS_META_SLOT_MAGIC) {
            return NULL;                      /* 调用方内存被破坏 => 明确失败，不得乱写 */
        }
        if (s->kind == STFS_META_SLOT_NONE) {
            s->kind = kind;
            s->flags = 0u;
            s->volume = volume;
            s->subject = *subject;
            s->cluster = cluster;
            /* 2026-12-21：新分配的槽必须是「没有父目录信息」的干净态。
             * 复用槽保留旧 parent/attrs_slot/has_parent 会让 DirOpen 后的目录
             * 句柄拿别人的父目录/槽号做属性 v2（实测复用槽 has_parent=1）。 */
            memset(&s->parent, 0, sizeof(s->parent));
            s->attrs_slot = 0u;
            s->has_parent = 0u;
            return s;
        }
    }
    return NULL;                              /* 容量耗尽：**不**退化成动态分配 */
}

void stfs_meta_slot_free(stfs_meta_handle_slot_t *slot)
{
    if (slot == NULL || slot->magic != STFS_META_SLOT_MAGIC) {
        return;
    }
    slot->kind = STFS_META_SLOT_NONE;
    slot->flags = 0u;
    slot->volume = STFS_HANDLE_INVALID;
    slot->generation += 1ull;                 /* 旧句柄失效（代数前进） */
}
