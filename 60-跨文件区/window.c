/*
 * window.c —— 动作 60（跨文件区）移交窗口 · 批 60-C
 *
 * 覆盖范围：
 *   AC-60.8  越半但未移交（crossed_half==1 && handed_over==0）：权威方仍为源侧、世代号不变
 *   AC-60.9  空窗口（count==0）：完全无操作，handed_over_count==0 且 mutated_subjects==0
 *
 * 约束：
 *   - 纯判定层：不做任何 I/O；无动态分配、无全局可变状态、无运行期检查宏。
 *   - 只依赖本包公开头 `stfs_crossfile.h`；不引入任何宿主头。
 *   - 未越半却移交（crossed_half==0 && handed_over==1）为非法组合：
 *     整窗口拒绝、不改动任何字段、不写 out（返回 STFS_XF_ERR_INVALID_HANDOVER）。
 */

#include "stfs_crossfile.h"

/* ------------------------------------------------------------------ */
/* 1. 内部工具：全部 static，不进入公开 ABI                           */
/* ------------------------------------------------------------------ */

static uint8_t stfs_xf_owner_is_valid(stfs_xf_owner_t o)
{
    if (o == STFS_XF_OWNER_NONE) {
        return 1u;
    }
    if (o == STFS_XF_OWNER_SOURCE) {
        return 1u;
    }
    if (o == STFS_XF_OWNER_TARGET) {
        return 1u;
    }
    return 0u;
}

/* ------------------------------------------------------------------ */
/* 2. 窗口初始化与主体追加                                            */
/* ------------------------------------------------------------------ */

int stfs_xf_window_init(stfs_xf_window_t *w, uint32_t gen)
{
    uint32_t i;

    if (w == NULL) {
        return STFS_XF_ERR_NULL;
    }

    for (i = 0u; i < STFS_XF_WINDOW_MAX_SUBJECTS; ++i) {
        w->subjects[i].subject_id = 0u;
        w->subjects[i].authority  = STFS_XF_OWNER_NONE;
        w->subjects[i].gen        = 0u;
    }

    w->count         = 0u;
    w->crossed_half  = 0u;
    w->handed_over   = 0u;
    w->authority     = STFS_XF_OWNER_SOURCE;
    w->gen           = gen;
    return STFS_XF_OK;
}

int stfs_xf_window_add_subject(stfs_xf_window_t *w, uint32_t subject_id,
                               stfs_xf_owner_t authority, uint32_t gen)
{
    uint32_t i;

    if (w == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (stfs_xf_owner_is_valid(authority) == 0u) {
        return STFS_XF_ERR_BADSTATE;
    }
    if (w->count >= STFS_XF_WINDOW_MAX_SUBJECTS) {
        return STFS_XF_ERR_FULL;
    }
    for (i = 0u; i < w->count; ++i) {
        if (w->subjects[i].subject_id == subject_id) {
            return STFS_XF_ERR_DUP;
        }
    }

    w->subjects[w->count].subject_id = subject_id;
    w->subjects[w->count].authority  = authority;
    w->subjects[w->count].gen        = gen;
    w->count++;
    return STFS_XF_OK;
}

/* ------------------------------------------------------------------ */
/* 3. 窗口执行（AC-60.8 / AC-60.9）                                   */
/* ------------------------------------------------------------------ */

int stfs_xf_window_run(stfs_xf_window_t *w, stfs_xf_window_result_t *out)
{
    uint32_t i;

    if (w == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (out == NULL) {
        return STFS_XF_ERR_NULL;
    }

    /* 非法组合：未越半却移交 -> 整窗口拒绝，不改动任何字段，不写 *out。 */
    if (w->crossed_half == 0u && w->handed_over != 0u) {
        return STFS_XF_ERR_INVALID_HANDOVER;
    }

    /* 越半且移交：真正移交。 */
    if (w->crossed_half != 0u && w->handed_over != 0u) {
        for (i = 0u; i < w->count; ++i) {
            w->subjects[i].authority = STFS_XF_OWNER_TARGET;
            w->subjects[i].gen       = w->subjects[i].gen + 1u;
        }
        w->authority = STFS_XF_OWNER_TARGET;
        w->gen       = w->gen + 1u;

        out->crossed_half      = w->crossed_half;
        out->handed_over       = w->handed_over;
        out->authority         = w->authority;
        out->gen               = w->gen;
        out->handed_over_count = w->count;
        out->mutated_subjects  = w->count;
        out->status            = STFS_XF_OK;
        return STFS_XF_OK;
    }

    /*
     * 其余情况都**完全无操作**：
     *   - 空窗口（count == 0）：handed_over_count = mutated_subjects = 0（AC-60.9）。
     *   - 越半未移交（crossed_half == 1 && handed_over == 0）：
     *     权威方仍为源侧、世代号保持不变、两个计数为 0（AC-60.8）。
     *   - 未越半未移交：同上，不提权。
     */
    out->crossed_half      = w->crossed_half;
    out->handed_over       = w->handed_over;
    out->authority         = w->authority;
    out->gen               = w->gen;
    out->handed_over_count = 0u;
    out->mutated_subjects  = 0u;
    out->status            = STFS_XF_OK;
    return STFS_XF_OK;
}
