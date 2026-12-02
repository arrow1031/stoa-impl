/*
 * authority.c —— 动作 60（跨文件区）权威判定与不对称规则 · 批 60-A
 *
 * 覆盖范围：
 *   AC-60.5  目标侧已确认 + 源侧未抹除 -> 判归目标侧且**即刻生效**（不对称规则核心）
 *   AC-60.6  源侧仍持有 + 目标侧无确认 -> **不立权**，条目进入**模糊地带**
 *   AC-60.7  批次内部分条目归属模糊时，已确定的条目仍即刻生效（**不连坐**）
 *
 * 约束：
 *   - 纯判定层：无动态分配、无全局可变状态、无运行期检查宏。
 *   - 只依赖本包公开头 `stfs_crossfile.h`；不引入任何宿主头。
 *   - 逐条判定为纯函数：相同事实输入恒得相同归属输出。
 *   - 本文件不定义任何盘上格式常量（跨文件区盘上结构留给后续批次）。
 */

#include "stfs_crossfile.h"
#include "xf_internal.h"   /* 公开面收窄批：单条判定/查重/单步推进/待提交写 的实现面 */

/* ------------------------------------------------------------------ */
/* 1. 内部工具：全部 static，不进入公开 ABI                           */
/* ------------------------------------------------------------------ */

static uint8_t stfs_xf_side_is_valid(stfs_xf_side_t side)
{
    if (side == STFS_XF_SIDE_ABSENT) {
        return 1u;
    }
    if (side == STFS_XF_SIDE_PRESENT) {
        return 1u;
    }
    return 0u;
}

static uint8_t stfs_xf_dst_is_valid(stfs_xf_dst_conf_t conf)
{
    if (conf == STFS_XF_DST_UNCONFIRMED) {
        return 1u;
    }
    if (conf == STFS_XF_DST_CONFIRMED) {
        return 1u;
    }
    return 0u;
}

static uint8_t stfs_xf_entry_is_valid(const stfs_xf_entry_t *entry)
{
    if (stfs_xf_side_is_valid(entry->src_side) == 0u) {
        return 0u;
    }
    if (stfs_xf_dst_is_valid(entry->dst_conf) == 0u) {
        return 0u;
    }
    return 1u;
}

static void stfs_xf_verdict_clear(stfs_xf_verdict_t *v)
{
    v->entry_id  = 0u;
    v->owner     = STFS_XF_OWNER_NONE;
    v->effective = 0u;
    v->ambiguous = 0u;
    v->status    = STFS_XF_OK;
}

static void stfs_xf_summary_clear(stfs_xf_batch_summary_t *s)
{
    s->total     = 0u;
    s->effective = 0u;
    s->ambiguous = 0u;
    s->none      = 0u;
}

/* ------------------------------------------------------------------ */
/* 2. 逐条判定（AC-60.5 / AC-60.6）                                   */
/* ------------------------------------------------------------------ */

int stfs_xf_judge_entry(const stfs_xf_entry_t *entry, stfs_xf_verdict_t *out)
{
    stfs_xf_owner_t   owner;
    uint8_t           effective;
    uint8_t           ambiguous;
    stfs_xf_verdict_t scratch;

    if (entry == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (out == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (stfs_xf_entry_is_valid(entry) == 0u) {
        return STFS_XF_ERR_BADSTATE;
    }

    owner     = STFS_XF_OWNER_NONE;
    effective = 0u;
    ambiguous = 0u;

    if (entry->dst_conf == STFS_XF_DST_CONFIRMED) {
        /*
         * AC-60.5（不对称规则核心）：
         * 目标侧已确认即立权，**即刻生效**；
         * 源侧是否仍持有该条目**不构成否决**——这里刻意不检查 src_side。
         */
        owner     = STFS_XF_OWNER_TARGET;
        effective = 1u;
        ambiguous = 0u;
    } else if (entry->src_side == STFS_XF_SIDE_PRESENT) {
        /*
         * AC-60.6：
         * 源侧仍持有，但目标侧没有任何确认 -> 不立权；
         * 该条目进入模糊地带，等待后续轮次的确认证据。
         */
        owner     = STFS_XF_OWNER_NONE;
        effective = 0u;
        ambiguous = 1u;
    } else {
        /*
         * 两侧均无主张：既不立权，也不进模糊地带
         * （没有争议可记，模糊地带只登记"存在但未定"的条目）。
         */
        owner     = STFS_XF_OWNER_NONE;
        effective = 0u;
        ambiguous = 0u;
    }

    /* 先在本地拼装完整结果，最后一次性落到调用方缓冲，不留中间态。 */
    stfs_xf_verdict_clear(&scratch);
    scratch.entry_id  = entry->entry_id;
    scratch.owner     = owner;
    scratch.effective = effective;
    scratch.ambiguous = ambiguous;
    scratch.status    = STFS_XF_OK;

    *out = scratch;
    return STFS_XF_OK;
}

/* ------------------------------------------------------------------ */
/* 3. 批量判定（AC-60.7：不连坐）                                     */
/* ------------------------------------------------------------------ */

int stfs_xf_judge_batch(const stfs_xf_entry_t *entries, uint32_t count,
                        stfs_xf_verdict_t *out, uint32_t out_cap,
                        uint32_t *out_count)
{
    uint32_t i;
    int32_t  rc;

    if (out_count == NULL) {
        return STFS_XF_ERR_NULL;
    }
    *out_count = 0u;

    if (count > STFS_XF_BATCH_MAX_ENTRIES) {
        return STFS_XF_ERR_RANGE;
    }
    if (count == 0u) {
        return STFS_XF_OK;
    }
    if (entries == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (out == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (out_cap < count) {
        /* 绝不部分截断：容量不足整批拒绝。 */
        return STFS_XF_ERR_CAPACITY;
    }

    /* 先整批校验事实字段，任一条非法即整批拒绝，避免半截输出。 */
    for (i = 0u; i < count; ++i) {
        if (stfs_xf_entry_is_valid(&entries[i]) == 0u) {
            return STFS_XF_ERR_BADSTATE;
        }
    }

    /*
     * AC-60.7：
     * 逐条独立判定，条与条之间不共享中间状态。
     * 某一条落入模糊地带，不改变、不阻塞同批其它已确定条目的即刻生效。
     */
    for (i = 0u; i < count; ++i) {
        rc = stfs_xf_judge_entry(&entries[i], &out[i]);
        if (rc != STFS_XF_OK) {
            return rc;
        }
    }

    *out_count = count;
    return STFS_XF_OK;
}

/* ------------------------------------------------------------------ */
/* 4. 批次汇总（供上层与测试打印可判读证据）                          */
/* ------------------------------------------------------------------ */

int stfs_xf_summarize(const stfs_xf_verdict_t *verdicts, uint32_t count,
                      stfs_xf_batch_summary_t *out)
{
    uint32_t i;
    uint32_t total;
    uint32_t eff;
    uint32_t amb;
    uint32_t none;

    if (out == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (count > STFS_XF_BATCH_MAX_ENTRIES) {
        return STFS_XF_ERR_RANGE;
    }

    total = 0u;
    eff   = 0u;
    amb   = 0u;
    none  = 0u;

    if (count == 0u) {
        stfs_xf_summary_clear(out);
        return STFS_XF_OK;
    }
    if (verdicts == NULL) {
        return STFS_XF_ERR_NULL;
    }

    /* 先校验整批，任一结果状态非成功即整批拒绝，不写 *out。 */
    for (i = 0u; i < count; ++i) {
        if (verdicts[i].status != STFS_XF_OK) {
            return STFS_XF_ERR_BADSTATE;
        }
    }

    for (i = 0u; i < count; ++i) {
        total++;
        if (verdicts[i].effective != 0u) {
            eff++;
        } else if (verdicts[i].ambiguous != 0u) {
            amb++;
        } else {
            none++;
        }
    }

    /* 三个分类计数之和恒等于 total。 */
    out->total     = total;
    out->effective = eff;
    out->ambiguous = amb;
    out->none      = none;
    return STFS_XF_OK;
}
