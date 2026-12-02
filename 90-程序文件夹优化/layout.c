/*
 * layout.c —— 动作 90（程序文件夹优化）批 90-C：放置策略（写区 / 程序区 / 内核长期稳定区）
 * ============================================================================
 * 覆盖：AC-90.6（程序文件区紧凑排列、无预留浪费）
 *       AC-90.7（写区按普通块规则：有预留与间隔）
 *       AC-90.8（> 64 MB 大文件独立成块且物理连续）
 *       AC-90.12（可引导卷上内核文件进长期稳定连续区；LBA 稳定性判据走包 70 的闸门）
 *
 * 三条纪律：
 *   1. **纯逻辑**：无动态分配、无全局可变状态、无宿主头 ⇒ 可 freestanding 编译
 *      （簇状态表、结果区都由调用方提供）。
 *   2. **不重写别包的规则**：
 *      · "哪个簇可被占用"只经包 `70` 的 `stfs_alloc_cluster_usable()`；
 *      · "可引导卷上内核文件禁迁"只经包 `70` 的 `stfs_defrag_block()`（`INV-6` 的唯一执行点）；
 *      本文件**没有**第二份"延迟释放不可用"或"内核文件禁迁"的判定。
 *   3. **几何不归本包**：簇大小由调用方给出；本包只做除法与相邻性判定，不定义几何常量。
 */

#include "stfs_proglayout.h"

/* ---- 内部：一小段工具 ---- */

static int prog_is_pow2(uint64_t v)
{
    return (v != 0u) && ((v & (v - 1u)) == 0u);
}

/** 该簇是否**可被新写入占用**（唯一实现点在包 70；这里只做转发与错误收敛）。 */
static int prog_cluster_free(const stfs_cluster_state_t *states, uint64_t index)
{
    uint8_t usable = 0u;

    if (stfs_alloc_cluster_usable(states[index], &usable) != STFS_BLK_OK) {
        return 0;   /* 非法簇状态：视为"不可用"，绝不把它当成空闲（从严） */
    }
    return (usable != 0u);
}

/* ---- 放置计划 ---- */

stfs_status_t stfs_prog_place_plan(const stfs_prog_place_request_t *req,
                                   uint64_t cluster_bytes,
                                   stfs_prog_place_plan_t *out)
{
    uint64_t clusters;
    uint32_t region;

    if (req == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->file_bytes == 0u || cluster_bytes == 0u || !prog_is_pow2(cluster_bytes)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->is_kernel_file > 1u || req->is_program_file > 1u) {
        return STFS_ERR_INVALID_ARG;
    }

    /* 区域：内核 > 程序 > 写区（优先级固定，与入参位组合无关地可判读）。 */
    if (req->is_kernel_file != 0u) {
        region = (uint32_t)STFS_PROG_REGION_KERNEL;
    } else if (req->is_program_file != 0u) {
        region = (uint32_t)STFS_PROG_REGION_PROGRAM;
    } else {
        region = (uint32_t)STFS_PROG_REGION_WRITE;
    }

    clusters = (req->file_bytes + cluster_bytes - 1u) / cluster_bytes;
    if (clusters == 0u) {
        clusters = 1u;
    }

    out->struct_size = (uint32_t)sizeof(stfs_prog_place_plan_t);
    out->region = region;
    out->required_clusters = clusters;
    out->dedicated_block = 0u;
    out->contiguous = 0u;
    out->long_term_stable = 0u;
    out->no_reserve = 0u;

    /* > 64 MB ⇒ 独立成块 + 物理连续（严格大于：等于 64 MB 不触发）。 */
    if (req->file_bytes > STFS_PROG_LARGE_FILE_BYTES) {
        out->dedicated_block = 1u;
        out->contiguous = 1u;
    }

    if (region == (uint32_t)STFS_PROG_REGION_KERNEL) {
        /* 内核文件：**一开始**就进长期稳定的连续区（不是"先分配再指望不迁移"）。 */
        out->dedicated_block = 1u;
        out->contiguous = 1u;
        out->long_term_stable = 1u;
        out->no_reserve = 1u;
    } else if (region == (uint32_t)STFS_PROG_REGION_PROGRAM) {
        /* 程序文件区：紧凑排列，无预留浪费（AC-90.6）。 */
        out->no_reserve = 1u;
    } else {
        /* 写区：按普通块规则 —— 有预留与间隔（AC-90.7）。 */
        out->no_reserve = 0u;
    }
    return STFS_OK;
}

/* ---- 连续区选择 ---- */

stfs_status_t stfs_prog_region_select(const stfs_cluster_state_t *states,
                                      uint64_t state_count,
                                      uint64_t start_hint,
                                      uint64_t required_clusters,
                                      uint64_t spare_clusters,
                                      uint8_t  tight,
                                      stfs_prog_region_pick_t *out)
{
    uint64_t run_start;
    uint64_t run_len;
    uint64_t want;
    uint64_t i;

    if (states == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (state_count == 0u || required_clusters == 0u || start_hint >= state_count) {
        return STFS_ERR_INVALID_ARG;
    }

    /* 紧凑区（程序 / 内核）不要预留；写区把 spare 也算进"必须连续"的长度里
     * —— 预留**必须与主体连续**，否则"间隔"会被误当成预留。 */
    want = required_clusters + (tight != 0u ? 0u : spare_clusters);
    if (want < required_clusters) {
        return STFS_ERR_INVALID_ARG;      /* 溢出保护 */
    }

    out->scanned = 0u;
    out->contiguous = 0u;
    out->reserved3[0] = 0u;
    out->reserved3[1] = 0u;
    out->reserved3[2] = 0u;
    out->reserved3[3] = 0u;
    out->reserved3[4] = 0u;
    out->reserved3[5] = 0u;
    out->reserved3[6] = 0u;

    run_start = start_hint;
    run_len = 0u;
    for (i = start_hint; i < state_count; ++i) {
        out->scanned++;
        if (prog_cluster_free(states, i)) {
            if (run_len == 0u) {
                run_start = i;
            }
            run_len++;
            if (run_len >= want) {
                out->start_cluster = run_start;
                out->clusters = required_clusters;
                out->reserved_clusters = (tight != 0u) ? 0u : spare_clusters;
                out->contiguous = 1u;   /* 逐个相邻且全为"可占用"，由上面的游程保证 */
                return STFS_OK;
            }
        } else {
            run_len = 0u;
        }
    }
    return STFS_ERR_NO_SPACE;
}

/* ---- 长期稳定性判据（跨包消费包 70 的整理闸门） ---- */

stfs_status_t stfs_prog_region_entry_fits(const stfs_prog_region_pick_t *region)
{
    if (region == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 起始簇 0 是"无对象"哨兵（包 50 的 `stfs_journal_entry_decode()` 会拒收它），
     * 不是可记录的区起点；"全 1"哨兵由包 50 的解码兜住（判定点在 50，不在这里重写）。 */
    if (region->start_cluster == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 长度字段是 32 位（包 50 的布局；批 B9 ③ 由 u16 加宽）⇒ 超过 `STFS_JOURNAL_ENTRY_MAX_LENGTH_CLUSTERS`
     * 的区域**记不进一条父日志条目**，也就谈不上"下次冷启动按它直读" ⇒ fail-closed。 */
    if (region->clusters == 0u ||
        region->clusters > (uint64_t)STFS_JOURNAL_ENTRY_MAX_LENGTH_CLUSTERS) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

stfs_status_t stfs_prog_kernel_placement_stable(const stfs_prog_region_pick_t *pick,
                                                uint64_t file_id,
                                                stfs_volume_kind_t volume,
                                                stfs_cluster_state_t *block_states,
                                                uint64_t block_clusters,
                                                stfs_defrag_result_t *out_defrag)
{
    stfs_defrag_request_t req;
    stfs_blk_status_t     rc;

    if (pick == NULL || block_states == NULL || out_defrag == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (pick->clusters == 0u || block_clusters < pick->clusters || block_clusters == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 只接受可引导卷（2026-11-12 收窄）：本入口的语义是「可引导卷上内核文件的稳定区」，
     * 而数据卷上包 70 的闸门不生效（`defrag.c`：`kind == STFS_VOLUME_BOOTABLE` 才拦）
     * ⇒ 这次调用会**真的搬块并释放旧块**，且走的是旧整理入口、不落脚印（`footprint_seq` 恒 0）。
     * 「闸门是卷条件相关的」这条证据改由用例**直接调包 70** 钉住（同一事实，不借判断入口）。 */
    if (volume != STFS_VOLUME_BOOTABLE) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 落盘侧前置（`AC-90.12` 落盘接线）：这段"长期稳定区"必须**记得进父日志条目**
     * （包 50 的 `child_cluster` u64 + `length_clusters` u32）。记不下就不叫"下次冷启动
     * 能按它直读" —— 故 fail-closed 拒绝，而不是报一个装不下的"稳定区"。 */
    if (stfs_prog_region_entry_fits(pick) != STFS_OK) {
        return STFS_ERR_INVALID_ARG;
    }

    /* 把"这一段就是内核文件所在的连续区"如实交给包 70 的整理面：
     * 请求里 `is_kernel_file = 1`、`allow_kernel_file_move = 1`（**故意**给最宽松的允许位），
     * 闸门由包 70 判定 —— 本包不重复实现 `INV-6`。 */
    req.kind = volume;
    req.file_id = file_id;
    req.old_lba = pick->start_cluster;
    req.new_lba = pick->start_cluster + 1024u;   /* 整理"想"搬到的位置（若闸门失效就会搬过去） */
    req.old_block_states = block_states;
    req.old_block_clusters = block_clusters;
    req.is_kernel_file = 1u;
    req.allow_kernel_file_move = 1u;
    req.enforce_kernel_gate = 1u;
    req.stop_after_offset_update = 0u;

    rc = stfs_defrag_block(&req, out_defrag);
    if (rc != STFS_BLK_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}
