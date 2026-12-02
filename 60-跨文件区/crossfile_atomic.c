/*
 * crossfile_atomic.c —— 动作 60（跨文件区）批 60-D 实现
 *
 * 本文件落实三件事（对应 stfs_crossfile.h 第 9 节）：
 *   AC-60.10 移交原子：全部主体只在**同一提交点**一次性翻转到目标侧；
 *            提交点之前的任何关键点中断，重放后归属仍唯一（全源侧或全目标侧），
 *            与未中断执行一致 —— 绝不会出现“部分主体已翻转”的中间态。
 *   AC-60.11 区满：容量不足时返回 STFS_XF_ERR_REGION_FULL，账本 used 保持原值、
 *            不写 *out_lba，调用方据此保留原条目（绝不静默丢弃、绝不截断）。
 *   AC-60.12 回收顺序：以单调动作序号锁定“目标侧确认”先于“回收”；
 *            未确认就回收返回 STFS_XF_ERR_ORDER，且不消耗序号、不改台账。
 *
 * 边界（与判定层同口径）：
 *   - 纯内存计算；无动态分配；无全局可变状态；无运行期检查宏；
 *   - 只含本包公开头，不引宿主头；
 *   - 不定义任何盘上布局 / 几何 / 偏移常量：区起始 LBA 与区容量全部由调用方给出
 *     （容量与几何换算归包 30）。
 */

#include "stfs_crossfile.h"
#include "xf_internal.h"   /* 公开面收窄批：单条判定/查重/单步推进/待提交写 的实现面 */

/* 归属取值是否落在两个移交端之一。 */
static int stfs_xf_is_side(stfs_xf_owner_t owner)
{
    if (owner == STFS_XF_OWNER_SOURCE || owner == STFS_XF_OWNER_TARGET) {
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 9.1 移交原子性（AC-60.10）                                          */
/* ------------------------------------------------------------------ */

/*
 * 唯一的提交点：同一时刻把**全部**主体翻到目标侧。
 * 本函数之外，任何入口都不改动主体归属。
 */
static void stfs_xf_handover_flip_all(stfs_xf_handover_t *h)
{
    uint32_t i;

    for (i = 0u; i < h->count; i++) {
        h->subjects[i].owner = h->target;
    }
    h->committed = 1u;
}

int stfs_xf_handover_init(stfs_xf_handover_t *h, stfs_xf_owner_t source,
                          stfs_xf_owner_t target, uint32_t steps_total)
{
    uint32_t i;

    if (h == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (stfs_xf_is_side(source) == 0 || stfs_xf_is_side(target) == 0) {
        return STFS_XF_ERR_BADSTATE;
    }
    if (source == target) {
        return STFS_XF_ERR_BADSTATE;
    }
    if (steps_total == 0u || steps_total > STFS_XF_HANDOVER_MAX_STEPS) {
        return STFS_XF_ERR_BADSTATE;
    }

    for (i = 0u; i < STFS_XF_HANDOVER_MAX_SUBJECTS; i++) {
        h->subjects[i].subject_id = 0u;
        h->subjects[i].owner = source;
    }
    h->count = 0u;
    h->source = source;
    h->target = target;
    h->steps_total = steps_total;
    h->steps_done = 0u;
    h->committed = 0u;
    return STFS_XF_OK;
}

int stfs_xf_handover_add(stfs_xf_handover_t *h, uint32_t subject_id)
{
    uint32_t i;

    if (h == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (h->committed != 0u) {
        return STFS_XF_ERR_BADSTATE;
    }
    for (i = 0u; i < h->count; i++) {
        if (h->subjects[i].subject_id == subject_id) {
            return STFS_XF_ERR_DUP;
        }
    }
    if (h->count >= STFS_XF_HANDOVER_MAX_SUBJECTS) {
        return STFS_XF_ERR_FULL;
    }

    h->subjects[h->count].subject_id = subject_id;
    h->subjects[h->count].owner = h->source;
    h->count++;
    return STFS_XF_OK;
}

int stfs_xf_handover_step(stfs_xf_handover_t *h, uint32_t *out_steps_done)
{
    if (h == NULL) {
        return STFS_XF_ERR_NULL;
    }

    if (h->committed == 0u) {
        h->steps_done++;
        if (h->steps_done >= h->steps_total) {
            h->steps_done = h->steps_total;
            stfs_xf_handover_flip_all(h);
        }
    }

    if (out_steps_done != NULL) {
        *out_steps_done = h->steps_done;
    }
    return STFS_XF_OK;
}

int stfs_xf_handover_replay(stfs_xf_handover_t *h)
{
    if (h == NULL) {
        return STFS_XF_ERR_NULL;
    }

    /* 未提交则补齐剩余关键点直至原子提交；已提交则原样返回（幂等）。 */
    while (h->committed == 0u) {
        int32_t rc = stfs_xf_handover_step(h, NULL);
        if (rc != STFS_XF_OK) {
            return rc;
        }
    }
    return STFS_XF_OK;
}

int stfs_xf_handover_authority(const stfs_xf_handover_t *h,
                               stfs_xf_owner_t *out_authority)
{
    stfs_xf_owner_t first;
    uint32_t i;

    if (h == NULL || out_authority == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (h->count == 0u) {
        *out_authority = h->source;
        return STFS_XF_OK;
    }

    first = h->subjects[0].owner;
    for (i = 1u; i < h->count; i++) {
        if (h->subjects[i].owner != first) {
            /* 存在两个权威方：明确报告，不写 *out_authority。 */
            return STFS_XF_ERR_NOT_UNIQUE;
        }
    }
    if (stfs_xf_is_side(first) == 0) {
        return STFS_XF_ERR_BADSTATE;
    }

    *out_authority = first;
    return STFS_XF_OK;
}

/* ------------------------------------------------------------------ */
/* 9.2 跨文件区满（AC-60.11）                                          */
/* ------------------------------------------------------------------ */

int stfs_xf_region_init(stfs_xf_region_t *r, uint64_t start_lba, uint64_t capacity)
{
    if (r == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (capacity == 0u) {
        return STFS_XF_ERR_RANGE;
    }

    r->start_lba = start_lba;
    r->capacity = capacity;
    r->used = 0u;
    return STFS_XF_OK;
}

int stfs_xf_region_reserve(stfs_xf_region_t *r, uint32_t clusters, uint64_t *out_lba)
{
    uint64_t need;
    uint64_t lba;

    if (r == NULL || out_lba == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (clusters == 0u) {
        return STFS_XF_ERR_RANGE;
    }

    need = (uint64_t)clusters;
    if (r->used > r->capacity || need > (r->capacity - r->used)) {
        /* 区满：账本不动、*out_lba 不写，调用方保留原条目（AC-60.11）。 */
        return STFS_XF_ERR_REGION_FULL;
    }

    lba = r->start_lba + r->used;
    if (lba < r->start_lba) {
        /* 起始 LBA 回绕：明确报错，绝不静默绕回。 */
        return STFS_XF_ERR_RANGE;
    }

    r->used += need;
    *out_lba = lba;
    return STFS_XF_OK;
}

/* ------------------------------------------------------------------ */
/* 9.3 回收顺序（AC-60.12）                                            */
/* ------------------------------------------------------------------ */

int stfs_xf_reclaim_init(stfs_xf_reclaim_t *x)
{
    if (x == NULL) {
        return STFS_XF_ERR_NULL;
    }

    x->next_seq = 1u;
    x->seq_confirm = 0u;
    x->seq_reclaim = 0u;
    x->confirmed = 0u;
    x->reclaimed = 0u;
    return STFS_XF_OK;
}

int stfs_xf_reclaim_confirm(stfs_xf_reclaim_t *x, uint32_t *out_seq)
{
    uint32_t seq;

    if (x == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (x->confirmed != 0u) {
        return STFS_XF_ERR_BADSTATE;
    }
    if (x->next_seq == 0u) {
        return STFS_XF_ERR_RANGE;
    }

    seq = x->next_seq;
    x->next_seq = seq + 1u;
    x->seq_confirm = seq;
    x->confirmed = 1u;

    if (out_seq != NULL) {
        *out_seq = seq;
    }
    return STFS_XF_OK;
}

int stfs_xf_reclaim_reclaim(stfs_xf_reclaim_t *x, uint32_t *out_seq)
{
    uint32_t seq;

    if (x == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (x->confirmed == 0u) {
        /* 回收先于目标侧确认：不消耗序号、不改台账（AC-60.12）。 */
        return STFS_XF_ERR_ORDER;
    }
    if (x->reclaimed != 0u) {
        return STFS_XF_ERR_BADSTATE;
    }
    if (x->next_seq == 0u) {
        return STFS_XF_ERR_RANGE;
    }

    seq = x->next_seq;
    x->next_seq = seq + 1u;
    x->seq_reclaim = seq;
    x->reclaimed = 1u;

    if (out_seq != NULL) {
        *out_seq = seq;
    }
    return STFS_XF_OK;
}
