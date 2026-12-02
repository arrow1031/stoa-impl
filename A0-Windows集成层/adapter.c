/*
 * adapter.c —— 包 A0（Windows 集成层）· 批 A0-B：适配层骨架（IPC 无关的派发）
 * ============================================================================
 * 对应 AC：AC-A0.9（目录遍历**不在适配层保存隐式状态**，游标在调用方）、
 *          AC-A0.12（`FlushFileBuffers` → `volume_flush(sync=1)`）。
 *
 * 设计纪律：
 *   - 核心操作**由调用方注入**（`stfs_win_core_ops_t`）。真实实现里这些函数指针由
 *     **IPC 客户端**填充 ⇒ 这是「进程边界」（AC-A0.1）的结构前提；适配层**不链接核心**。
 *   - 适配层**零自有状态**：本文件只有函数，**没有任何文件作用域可变对象、没有缓存、
 *     没有分配**（这正是 AC-A0.11「不新建元数据缓存」在骨架上的体现）。
 *   - 纯逻辑：无宿主头、无分配 ⇒ 可 freestanding 编译。
 */

#include "stfs_winmap.h"

stfs_status_t stfs_win_enum_step(const stfs_win_core_t *core, uint64_t filter,
                                 const stfs_cursor_t *cursor_in, uint32_t max_entries,
                                 stfs_dir_entry_t *entries,
                                 stfs_dir_enum_result_t *out)
{
    stfs_dir_enum_options_t opts;

    if (core == NULL || out == NULL || entries == NULL || max_entries == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (core->ops == NULL || core->ops->dir_enum == NULL) {
        return STFS_ERR_NOT_READY;
    }

    /* 转译：把 Win32 一侧的参数装进核心的选项结构。
     * **游标原样透传**（`cursor_in` 为 NULL 就传 NULL = 从头）——
     * 适配层既不解释也不保存它，这就是"游标在调用方"的落地方式。 */
    opts.struct_size = (uint32_t)sizeof(stfs_dir_enum_options_t);
    opts.reserved0 = 0u;
    opts.handle = core->volume;
    opts.filter = filter;
    opts.max_entries = max_entries;
    opts.want_subjects = 0u;
    opts.cursor = cursor_in;

    out->struct_size = (uint32_t)sizeof(stfs_dir_enum_result_t);
    out->entry_count = 0u;
    out->affected_count = 0u;
    out->reserved0 = 0u;
    out->entries = entries;
    out->affected = NULL;

    return core->ops->dir_enum(&opts, out);
}

stfs_status_t stfs_win_flush(const stfs_win_core_t *core)
{
    if (core == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (core->ops == NULL || core->ops->volume_flush == NULL) {
        return STFS_ERR_NOT_READY;
    }

    /* `FlushFileBuffers` 的语义是"**要求落盘**" ⇒ sync 恒为 **1**。
     * 传 0 会退化成"只刷缓存"，用户以为已落盘而其实没有。 */
    return core->ops->volume_flush(core->volume, 1u);
}

uint64_t stfs_win_case_caps_missing(uint64_t caps)
{
    return STFS_WIN_CASE_CAPS_REQUIRED & ~caps;
}

stfs_status_t stfs_win_require_case_caps(uint64_t caps)
{
    if (stfs_win_case_caps_missing(caps) != 0u) {
        /* 缺一即拒绝：**不降级挂载**（降级会丢掉原名或与 Windows 应用不兼容）。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    return STFS_OK;
}
