/*
 * mark.c —— 包 90（程序文件夹优化）· 批 90-B：程序标记模型（继承 / 可覆盖 / 三态 / 主体归属）
 * ============================================================================
 * 对应 AC：AC-90.1（只递增 PARENT_LOG_ENTRY 主体）、AC-90.2（链式继承）、
 *          AC-90.3（改父立即生效）、AC-90.4（显式覆盖不跟随）、AC-90.5（三态创建）。
 *
 * 实现纪律（开发包 §关键设计点 1 / 2）：
 *   - **只存显式设置**：节点上的 `mark` 只有三种取值（未设置 / 显式 false / 显式 true）；
 *     有效值在**读取时沿链向上解析**（`stfs_prog_mark_resolve`），**不在**创建时把标记
 *     复制到子项——复制会导致"改父后已存在的子项不跟随"，正是 AC-90.3 / AC-90.4 要防的。
 *   - **主体归属唯一实现点**：类型标记存在**父日志条目**里 ⇒ 待失效主体恒为
 *     `STFS_SUBJECT_PARENT_LOG_ENTRY`（a = FolderId、b = 条目下标），**绝不动文件夹主体**
 *     （AC-90.1）。实现侧不得另造 `FOLDER_LOG` 主体。
 *   - **纯逻辑**：无宿主头、无动态分配、无全局可变状态 ⇒ 可 freestanding 编译。
 */

#include "stfs_progdetect_internal.h"   /* 包内 SPI：stfs_prog_mark_entry_type()（2026-11-13 表面收窄） */

/** 标记取值是否合法（只有三种）。 */
stfs_status_t stfs_prog_mark_entry_type(uint32_t mark, uint8_t *out_type)
{
    if (out_type == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 三态 → 包 50 的 `type` 字节：**只做映射，不拼字节**（编码归 50）。
     * 反向不另立函数（读回时用本函数比对），免得两个方向的表各自漂移。 */
    if (mark == STFS_PROG_MARK_UNSET) {
        *out_type = (uint8_t)STFS_JOURNAL_ENTRY_TYPE_UNSET;
        return STFS_OK;
    }
    if (mark == STFS_PROG_MARK_EXPLICIT_FALSE) {
        *out_type = (uint8_t)STFS_JOURNAL_ENTRY_TYPE_NORMAL;
        return STFS_OK;
    }
    if (mark == STFS_PROG_MARK_EXPLICIT_TRUE) {
        *out_type = (uint8_t)STFS_JOURNAL_ENTRY_TYPE_PROGRAM;
        return STFS_OK;
    }
    return STFS_ERR_INVALID_ARG; /* 未知标记：**不猜测、不写 out** */
}

/**
 * 标记取值是否合法（只有三种）。
 *
 * 判据本体**下沉**到 `stfs_prog_mark_entry_type()`（落盘侧的唯一映射点）：
 * "这个标记能落进父日志条目的 1 字节类型字段吗"与"这个标记合法吗"是同一件事，
 * 各写一份就会在 `type` 的合法域变化时只改一处（§14.4）。
 */
static int mk_mark_valid(uint32_t m)
{
    uint8_t type_byte = 0u;

    return (stfs_prog_mark_entry_type(m, &type_byte) == STFS_OK) ? 1 : 0;
}

stfs_status_t stfs_prog_mark_from_dir_create(uint32_t program_folder_set,
                                             uint32_t program_folder,
                                             uint32_t *out_mark)
{
    if (out_mark == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (program_folder_set == STFS_PROGRAM_FOLDER_INHERIT) {
        /* 三态：未指定 ⇒ 继承。此时 `program_folder` **被忽略**——
         * 这正是"未指定"与"显式设为 false"必须能区分开的原因。 */
        *out_mark = STFS_PROG_MARK_UNSET;
        return STFS_OK;
    }
    if (program_folder_set == STFS_PROGRAM_FOLDER_EXPLICIT) {
        *out_mark = (program_folder != 0u) ? STFS_PROG_MARK_EXPLICIT_TRUE
                                           : STFS_PROG_MARK_EXPLICIT_FALSE;
        return STFS_OK;
    }
    return STFS_ERR_INVALID_ARG;   /* 未知 set 值：**不猜测**，直接拒绝且不写 out */
}

stfs_status_t stfs_prog_mark_subject_of(const stfs_prog_node_t *node, stfs_subject_t *out)
{
    if (node == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (node->struct_size < (uint32_t)sizeof(stfs_prog_node_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (!mk_mark_valid(node->mark)) {
        return STFS_ERR_INVALID_ARG;
    }

    /* **唯一实现点**：类型标记是父日志条目的内容 ⇒ 只递增该主体世代，不动文件夹主体。 */
    out->kind = (uint32_t)STFS_SUBJECT_PARENT_LOG_ENTRY;
    out->reserved0 = 0u;
    out->a = (uint64_t)node->folder_id;      /* a = FolderId */
    out->b = (uint64_t)node->entry_index;    /* b = 条目下标 */
    out->gen = (stfs_gen_t)0u;               /* 世代由世代映射填；本包不持有世代 */
    out->reserved1 = 0u;
    return STFS_OK;
}

stfs_status_t stfs_prog_mark_resolve(const stfs_prog_tree_t *tree, uint32_t index,
                                     uint32_t *out_is_program)
{
    uint32_t cur;
    uint32_t hops;

    if (tree == NULL || out_is_program == NULL || tree->nodes == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (tree->struct_size < (uint32_t)sizeof(stfs_prog_tree_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (index >= tree->count) {
        return STFS_ERR_INVALID_ARG;
    }

    cur = index;
    /* 沿链向上找**最近的**显式标记。深度上限同时充当**防环**闸门：
     * 环会在有限步内被上限拦下（返回非法），而不是把热路径拖死。 */
    for (hops = 0u; hops <= STFS_PROG_MARK_MAX_DEPTH; hops++) {
        const stfs_prog_node_t *n = &tree->nodes[cur];

        if (n->struct_size < (uint32_t)sizeof(stfs_prog_node_t)) {
            return STFS_ERR_STRUCT_SIZE_INVALID;
        }
        if (!mk_mark_valid(n->mark)) {
            return STFS_ERR_INVALID_ARG;
        }
        if (n->mark == STFS_PROG_MARK_EXPLICIT_TRUE) {
            *out_is_program = 1u;
            return STFS_OK;
        }
        if (n->mark == STFS_PROG_MARK_EXPLICIT_FALSE) {
            *out_is_program = 0u;
            return STFS_OK;
        }
        if (n->parent == STFS_PROG_NODE_ROOT) {
            /* 走到根都没有显式标记 ⇒ 不是程序文件夹（**安全兜底**，不猜）。 */
            *out_is_program = 0u;
            return STFS_OK;
        }
        if (n->parent >= tree->count) {
            return STFS_ERR_INVALID_ARG;
        }
        cur = n->parent;
    }
    return STFS_ERR_INVALID_ARG;   /* 超过深度上限 ⇒ 判非法 */
}

stfs_status_t stfs_prog_mark_set(stfs_prog_tree_t *tree, uint32_t index, uint32_t mark,
                                 stfs_subject_t *out_subject)
{
    stfs_prog_node_t *n;

    if (tree == NULL || tree->nodes == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (tree->struct_size < (uint32_t)sizeof(stfs_prog_tree_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (index >= tree->count) {
        return STFS_ERR_INVALID_ARG;
    }
    if (!mk_mark_valid(mark)) {
        return STFS_ERR_INVALID_ARG;
    }

    n = &tree->nodes[index];
    if (n->struct_size < (uint32_t)sizeof(stfs_prog_node_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }

    /* 只改**这一层**的显式值；子项一律不写（有效值靠读取时解析 ⇒ 改父立即生效）。 */
    n->mark = mark;

    if (out_subject != NULL) {
        return stfs_prog_mark_subject_of(n, out_subject);
    }
    return STFS_OK;
}

/* ==========================================================================
 * 批 E4-补：`propagate` 的**子树枚举原语**（契约见公开头 §"子树枚举原语"）
 * ========================================================================== */

/**
 * `node` 是否在 `ancestor` 的子树里（严格后代，不含自身）。
 *
 * 用"向上追溯 + 跳数上限"而不是递归/队列：**零分配**，且畸形树（父链成环）不会挂死
 * （超过 `STFS_PROG_MARK_MAX_DEPTH` 跳即判"不可达"，与 `stfs_prog_mark_resolve` 的防环口径一致）。
 */
static int mk_is_descendant(const stfs_prog_tree_t *tree, uint32_t ancestor, uint32_t node)
{
    uint32_t cur = node;
    uint32_t hops = 0u;

    while (cur != STFS_PROG_NODE_ROOT) {
        if (cur >= tree->count) {
            return 0;                     /* 父下标越界：按"不可达"处理，不猜 */
        }
        cur = tree->nodes[cur].parent;
        if (cur == ancestor) {
            return 1;
        }
        hops++;
        if (hops > STFS_PROG_MARK_MAX_DEPTH) {
            return 0;                     /* 成环/过深：不认可达（不挂死） */
        }
    }
    return 0;
}

stfs_status_t stfs_prog_mark_subtree_subjects(const stfs_prog_tree_t *tree, uint32_t index,
                                              uint32_t include_self, stfs_subject_t *out,
                                              uint32_t capacity, uint32_t *out_count)
{
    uint32_t i;
    uint32_t need = 0u;
    uint32_t written = 0u;
    stfs_status_t rc;

    if (tree == NULL || out_count == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (tree->nodes == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (tree->struct_size < (uint32_t)sizeof(stfs_prog_tree_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (index >= tree->count) {
        return STFS_ERR_INVALID_ARG;
    }
    if (tree->nodes[index].struct_size < (uint32_t)sizeof(stfs_prog_node_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }

    /* 第一趟：只数，不写（容量不足时**一个字都不许写**）。 */
    if (include_self != 0u) {
        need = 1u;
    }
    for (i = 0u; i < tree->count; i++) {
        if (i == index) {
            continue;
        }
        if (tree->nodes[i].struct_size < (uint32_t)sizeof(stfs_prog_node_t)) {
            continue;                     /* 未初始化的槽位：跳过（不算受影响） */
        }
        if (mk_is_descendant(tree, index, i) != 0) {
            need++;
        }
    }
    *out_count = need;
    if (need == 0u) {
        return STFS_OK;                   /* 无后代且不含自身：合法的空结果 */
    }
    if (out == NULL || capacity < need) {
        return STFS_ERR_NO_SPACE;         /* 不截断、不半写；调用方按 *out_count 扩容后重试 */
    }

    /* 第二趟：按下标升序写（顺序确定 ⇒ 输出可复现）。 */
    if (include_self != 0u) {
        rc = stfs_prog_mark_subject_of(&tree->nodes[index], &out[written]);
        if (rc != STFS_OK) {
            return rc;
        }
        written++;
    }
    for (i = 0u; i < tree->count && written < need; i++) {
        if (i == index) {
            continue;
        }
        if (tree->nodes[i].struct_size < (uint32_t)sizeof(stfs_prog_node_t)) {
            continue;
        }
        if (mk_is_descendant(tree, index, i) == 0) {
            continue;
        }
        rc = stfs_prog_mark_subject_of(&tree->nodes[i], &out[written]);
        if (rc != STFS_OK) {
            return rc;
        }
        written++;
    }
    *out_count = written;
    return STFS_OK;
}
