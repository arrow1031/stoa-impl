/*
 * crossfile.c —— 动作 60（跨文件区）条目表与即时提交 · 批 60-B
 *
 * 覆盖范围：
 *   AC-60.1  即时回报：提交只动内存条目表，分配顺序区间并立即返回，
 *            分发不在即时路径上（本文件不调用任何写回调）。
 *
 * 约束：
 *   - 无动态分配、无全局可变状态、无运行期检查宏。
 *   - 只依赖本包公开头 `stfs_crossfile.h`，不引入任何宿主头。
 *   - 不定义盘上格式常量：起始 LBA 与簇数全部由调用方给出。
 *   - 分发入口由 `distribute.c` 实现；本文件只实现内存表与即时提交。
 */

#include "stfs_crossfile.h"
#include "xf_internal.h"   /* 公开面收窄批：单条判定/查重/单步推进/待提交写 的实现面 */

/* ------------------------------------------------------------------ */
/* 1. 内部工具：全部 static，不进入公开 ABI                           */
/* ------------------------------------------------------------------ */

static void stfs_xf_record_clear(stfs_xf_record_t *rec)
{
    rec->entry_id  = 0u;
    rec->folder_id = 0u;
    rec->file_id   = 0u;
    rec->src_side  = STFS_XF_SIDE_ABSENT;
    rec->dst_conf  = STFS_XF_DST_UNCONFIRMED;
    rec->clusters  = 0u;
    rec->lba       = 0u;
    rec->live      = 0u;
}

static void stfs_xf_write_rec_clear(stfs_xf_write_rec_t *w)
{
    w->lba       = 0u;
    w->clusters  = 0u;
    w->folder_id = 0u;
    w->batch_id  = 0u;
}

/* ------------------------------------------------------------------ */
/* 2. 条目表初始化与查找                                              */
/* ------------------------------------------------------------------ */

int stfs_xf_table_init(stfs_xf_table_t *t, uint64_t start_lba,
                       stfs_xf_write_fn write_fn, void *write_ctx)
{
    uint32_t i;

    if (t == NULL) {
        return STFS_XF_ERR_NULL;
    }

    for (i = 0u; i < STFS_XF_TABLE_MAX_ENTRIES; ++i) {
        stfs_xf_record_clear(&t->records[i]);
    }

    t->count       = 0u;
    t->live_count  = 0u;
    t->next_lba    = start_lba;
    t->next_batch  = 0u;
    t->write_fn    = write_fn;
    t->write_ctx   = write_ctx;

    return STFS_XF_OK;
}

int stfs_xf_table_find(const stfs_xf_table_t *t, uint32_t entry_id,
                       uint32_t *out_index)
{
    uint32_t i;

    if (t == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (out_index == NULL) {
        return STFS_XF_ERR_NULL;
    }

    for (i = 0u; i < t->count; ++i) {
        if (t->records[i].entry_id == entry_id) {
            *out_index = i;
            return STFS_XF_OK;
        }
    }

    return STFS_XF_ERR_NOTFOUND;
}

/* ------------------------------------------------------------------ */
/* 3. 即时提交（AC-60.1）                                             */
/* ------------------------------------------------------------------ */

int stfs_xf_commit(stfs_xf_table_t *t, const stfs_xf_record_t *rec)
{
    uint32_t          index;
    uint64_t          max_lba;
    stfs_xf_record_t *slot;

    if (t == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (rec == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (rec->clusters == 0u) {
        return STFS_XF_ERR_RANGE;
    }
    if (t->count >= STFS_XF_TABLE_MAX_ENTRIES) {
        return STFS_XF_ERR_FULL;
    }
    if (stfs_xf_table_find(t, rec->entry_id, &index) == STFS_XF_OK) {
        return STFS_XF_ERR_DUP;
    }

    max_lba = ~((uint64_t)0);
    if (t->next_lba > (max_lba - (uint64_t)rec->clusters)) {
        return STFS_XF_ERR_RANGE;
    }

    slot = &t->records[t->count];
    slot->entry_id  = rec->entry_id;
    slot->folder_id = rec->folder_id;
    slot->file_id   = rec->file_id;
    slot->src_side  = rec->src_side;
    slot->dst_conf  = rec->dst_conf;
    slot->clusters  = rec->clusters;
    slot->lba       = t->next_lba;
    slot->live      = 1u;

    t->next_lba  += (uint64_t)rec->clusters;
    t->count++;
    t->live_count++;

    /*
     * AC-60.1：即时回报。
     * 提交路径到此结束：只改内存表并分配顺序区间，
     * 不调用 write_fn，不等任何分发批次完成。
     */
    return STFS_XF_OK;
}

/* ------------------------------------------------------------------ */
/* 4. trace 初始化                                                    */
/* ------------------------------------------------------------------ */

int stfs_xf_trace_init(stfs_xf_trace_t *trace)
{
    uint32_t i;

    if (trace == NULL) {
        return STFS_XF_ERR_NULL;
    }

    for (i = 0u; i < STFS_XF_TRACE_MAX_WRITES; ++i) {
        stfs_xf_write_rec_clear(&trace->writes[i]);
    }

    trace->write_count    = 0u;
    trace->batch_count    = 0u;
    trace->total_clusters = 0u;
    trace->overflow       = 0u;

    return STFS_XF_OK;
}
