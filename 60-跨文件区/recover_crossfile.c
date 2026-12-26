/*
 * recover_crossfile.c —— 动作 60（跨文件区）恢复表 · 批 60-C
 *
 * 覆盖范围：
 *   AC-60.4  恢复表 5 行逐行行为正确（把重启后观测到的持久转移状态映射到唯一恢复动作）
 *
 *   行 1 COMMITTED   已提交、未分发                 -> 重新分发     REDO
 *   行 2 DISTRIBUTED 已分发、目标未确认             -> 标记模糊     AMBIG
 *   行 3 CONFIRMED   目标已确认、源未抹除           -> 抹除源侧     ERASE
 *   行 4 COMPLETED   源已抹除、目标已确认           -> 无操作       NONE
 *   行 5 DANGLING    源已抹除、目标未确认           -> 回滚恢复源   RESTORE
 *
 * 约束：
 *   - 纯判定层：只判定、不执行任何 I/O；动作由调用方落实。
 *   - 无动态分配、无全局可变状态、无运行期检查宏；不引入任何宿主头。
 *   - 本文件不定义任何盘上格式常量（跨文件区盘上结构留给后续批次）。
 */

#include "stfs_crossfile.h"

/* ------------------------------------------------------------------ */
/* 1. 内部工具：全部 static，不进入公开 ABI                           */
/* ------------------------------------------------------------------ */

static uint8_t stfs_xf_flag_is_valid(uint8_t v)
{
    if (v == 0u) {
        return 1u;
    }
    if (v == 1u) {
        return 1u;
    }
    return 0u;
}

/* ------------------------------------------------------------------ */
/* 2. 逐行判定（AC-60.4）                                             */
/* ------------------------------------------------------------------ */

int stfs_xf_recover_row(const stfs_xf_recovery_input_t *in,
                        stfs_xf_recovery_verdict_t *out)
{
    stfs_xf_recovery_verdict_t v;

    if (in == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (out == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (stfs_xf_flag_is_valid(in->distributed) == 0u) {
        return STFS_XF_ERR_BADSTATE;
    }
    if (stfs_xf_flag_is_valid(in->dst_confirmed) == 0u) {
        return STFS_XF_ERR_BADSTATE;
    }
    if (stfs_xf_flag_is_valid(in->src_erased) == 0u) {
        return STFS_XF_ERR_BADSTATE;
    }

    /* 先在本地拼装完整结果，最后一次性落到调用方缓冲，不留中间态。 */
    v.entry_id = in->entry_id;
    v.status   = STFS_XF_OK;

    if (in->src_erased != 0u) {
        if (in->dst_confirmed != 0u) {
            /* 行 4：已完成（源已抹除 + 目标已确认） */
            v.row    = STFS_XF_RROW_COMPLETED;
            v.action = STFS_XF_REC_NONE;
            v.owner  = STFS_XF_OWNER_TARGET;
        } else {
            /* 行 5：悬空（源已抹除 + 目标未确认） -> 回滚恢复源 */
            v.row    = STFS_XF_RROW_DANGLING;
            v.action = STFS_XF_REC_RESTORE;
            v.owner  = STFS_XF_OWNER_SOURCE;
        }
    } else if (in->dst_confirmed != 0u) {
        /* 行 3：已确认（目标已确认 + 源未抹除） -> 抹除源侧 */
        v.row    = STFS_XF_RROW_CONFIRMED;
        v.action = STFS_XF_REC_ERASE;
        v.owner  = STFS_XF_OWNER_TARGET;
    } else if (in->distributed != 0u) {
        /* 行 2：已分发、目标未确认 -> 标记模糊地带 */
        v.row    = STFS_XF_RROW_DISTRIBUTED;
        v.action = STFS_XF_REC_AMBIG;
        v.owner  = STFS_XF_OWNER_NONE;
    } else {
        /* 行 1：已提交、未分发 -> 重新分发 */
        v.row    = STFS_XF_RROW_COMMITTED;
        v.action = STFS_XF_REC_REDO;
        v.owner  = STFS_XF_OWNER_SOURCE;
    }

    *out = v;
    return STFS_XF_OK;
}

/* ------------------------------------------------------------------ */
/* 3. 名称映射（供证据打印），永不返回 NULL                           */
/* ------------------------------------------------------------------ */

const char *stfs_xf_recovery_row_name(stfs_xf_recovery_row_t row)
{
    switch (row) {
    case STFS_XF_RROW_COMMITTED:
        return "COMMITTED";
    case STFS_XF_RROW_DISTRIBUTED:
        return "DISTRIBUTED";
    case STFS_XF_RROW_CONFIRMED:
        return "CONFIRMED";
    case STFS_XF_RROW_COMPLETED:
        return "COMPLETED";
    case STFS_XF_RROW_DANGLING:
        return "DANGLING";
    default:
        return "UNKNOWN";
    }
}

const char *stfs_xf_recovery_action_name(stfs_xf_recovery_action_t action)
{
    switch (action) {
    case STFS_XF_REC_NONE:
        return "NONE";
    case STFS_XF_REC_REDO:
        return "REDO";
    case STFS_XF_REC_AMBIG:
        return "AMBIG";
    case STFS_XF_REC_ERASE:
        return "ERASE";
    case STFS_XF_REC_RESTORE:
        return "RESTORE";
    default:
        return "UNKNOWN";
    }
}
