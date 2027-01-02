/*
 * distribute.c —— 动作 60（跨文件区）分发管线 · 批 60-B
 *
 * 覆盖范围：
 *   AC-60.2  逐条抹除：整批写入全部成功后才把本文件夹的条目逐条置为不在册，
 *            其它文件夹的条目逐项保持原样（不清整批）。
 *   AC-60.3  按文件夹聚合：同一文件夹一次分发批次、写调用按 lba 升序且连续。
 *
 * 约束：
 *   - 无动态分配、无全局可变状态、无运行期检查宏。
 *   - 只依赖本包公开头 `stfs_crossfile.h`，不引入任何宿主头。
 *   - 不定义盘上格式常量：起始 LBA 与簇数全部由调用方给出，本层只做顺序调度。
 *   - 写序一律经注入的假写回调交给调用方（本批不碰真盘、不定义盘上布局）。
 */

#include "stfs_crossfile.h"

/* ------------------------------------------------------------------ */
/* 1. 内部工具：全部 static，不进入公开 ABI                           */
/* ------------------------------------------------------------------ */

/*
 * 按下标数组把候选条目按 lba 升序排列（选择排序）。
 * 固定下标数组由调用方提供栈缓冲，本函数不做任何分配。
 */
static void stfs_xf_sort_by_lba(const stfs_xf_table_t *t, uint32_t *idx, uint32_t n)
{
    uint32_t i;
    uint32_t j;
    uint32_t best;
    uint32_t tmp;

    if (n < 2u) {
        return;
    }

    for (i = 0u; i + 1u < n; ++i) {
        best = i;
        for (j = i + 1u; j < n; ++j) {
            if (t->records[idx[j]].lba < t->records[idx[best]].lba) {
                best = j;
            }
        }
        if (best != i) {
            tmp = idx[i];
            idx[i] = idx[best];
            idx[best] = tmp;
        }
    }
}

/* 收集本文件夹在册条目的槽位下标，返回条数。 */
static uint32_t stfs_xf_collect_live(const stfs_xf_table_t *t, uint32_t folder_id,
                                     uint32_t *idx)
{
    uint32_t i;
    uint32_t n;

    n = 0u;
    for (i = 0u; i < t->count; ++i) {
        if (t->records[i].live != 0u && t->records[i].folder_id == folder_id) {
            idx[n] = i;
            n++;
        }
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* 2. 分发入口（AC-60.2 / AC-60.3）                                   */
/* ------------------------------------------------------------------ */

int stfs_xf_distribute(stfs_xf_table_t *t, uint32_t folder_id,
                       stfs_xf_trace_t *trace)
{
    uint32_t idx[STFS_XF_TABLE_MAX_ENTRIES];
    uint32_t n;
    uint32_t i;
    uint32_t batch_id;
    uint32_t clusters_sum;
    uint32_t trace_base;
    int32_t  rc;

    if (t == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (t->write_fn == NULL) {
        /* 未注入写回调：本批不允许"直接下发到盘"，明确报错而非静默跳过。 */
        return STFS_XF_ERR_NULL;
    }

    n = stfs_xf_collect_live(t, folder_id, idx);
    if (n == 0u) {
        /* 该文件夹没有在册条目：无可分发内容。 */
        return STFS_XF_ERR_NOTFOUND;
    }

    trace_base = 0u;
    if (trace != NULL) {
        /*
         * AC-60.3 边界：trace 槽位必须是"够整批用"才开工；
         * 容量不足整批拒绝，绝不部分记录（截断会掩盖真实写序列）。
         */
        if (trace->write_count > (STFS_XF_TRACE_MAX_WRITES - n)) {
            return STFS_XF_ERR_CAPACITY;
        }
        trace_base = trace->write_count;
    }

    /* 一个文件夹 = 一个分发批次：批次号只自增一次，且不能回绕。 */
    if (t->next_batch == 0xFFFFFFFFu) {
        return STFS_XF_ERR_FULL;
    }
    batch_id = t->next_batch;

    /* AC-60.3：写调用按 lba 升序发出，构成一次顺序写入。 */
    stfs_xf_sort_by_lba(t, idx, n);

    clusters_sum = 0u;
    for (i = 0u; i < n; ++i) {
        const stfs_xf_record_t *r = &t->records[idx[i]];

        rc = t->write_fn(t->write_ctx, folder_id, batch_id, r->lba, r->clusters);
        if (rc != STFS_XF_OK) {
            /*
             * 任一次写失败：整批不抹除、不动 trace 计数，
             * 表状态保持调用前原样，由上层重试。
             */
            return STFS_XF_ERR_IO;
        }
        if (trace != NULL) {
            trace->writes[trace_base + i].lba       = r->lba;
            trace->writes[trace_base + i].clusters  = r->clusters;
            trace->writes[trace_base + i].folder_id = folder_id;
            trace->writes[trace_base + i].batch_id  = batch_id;
        }
        clusters_sum += r->clusters;
    }

    /*
     * AC-60.2：整批全部写成功后，才把**本文件夹的这些条目逐条**抹除；
     * 其它文件夹的条目一个字段都不动。
     */
    for (i = 0u; i < n; ++i) {
        t->records[idx[i]].live = 0u;
        t->live_count--;
    }

    t->next_batch = batch_id + 1u;

    if (trace != NULL) {
        trace->write_count    = trace_base + n;
        trace->batch_count++;
        trace->total_clusters += clusters_sum;
    }

    return STFS_XF_OK;
}
