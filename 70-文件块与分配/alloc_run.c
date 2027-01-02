/*
 * alloc_run.c — 包 70（文件块与分配）· 批 70-F
 * **有状态空闲空间分配器**：运行期入口（分配 / 归还 / 保留）。
 *
 * 依据：`决策-有状态分配器.md` §3（运行期接口）· §7 R1/R2/R3/R4 · §8.2（hold/unhold 保留）·
 * §9.2（失败语义：放不下 vs 越额、未持有 vs 重复释放、坏簇跳过并记账）。
 *
 * 三档出路（互不静默混淆，§8.2）：
 *   空闲 --reserve--> 已发出 --release--> 空闲
 *   空闲/已用(重建) --hold--> 保留 --unhold--> 空闲
 * 其中 `hold` 的"已用(重建)"入口正是**回收授权通道**（R3：回收只在分配器报该段"已用"
 * 时才使用；§8.3：`note_extent` + `hold` 合起来是"标回已用"的宿主侧形态）。
 *
 * 纪律：无动态分配、无运行期断言、不含宿主头；几何/容量/簇号一律从入参来。
 */

#include "alloc_internal.h"

/* 小请求阈值（簇）：1MiB 写的数据分配为 257 簇走大请求；映射块/元数据 COW 为 1..数簇走小请求。 */
#define STFS_BLK_SMALL_REQUEST_MAX 16u

/**
 * 候选段的裁决（逐簇问，与权威判据一一对应）：
 *   0 = 全好（可发）；1 = **含坏簇**（一律不发，授权降级也不能把坏簇当好）；
 *   2 = **坏道**判据"查不到"；3 = **含冷却簇**（B10/J2：没冷透的簇不可复用）；
 *   4 = **冷却**判据"查不到"（fail-closed：未知不得当成"不冷却"）。
 *
 * 为什么坏道先于冷却：坏道是**永久**否决（授权降级也不能放行），冷却是**暂时**否决。
 * 先判永久的那一条，报告里"含坏簇"的成因就不会被"在冷却"掩盖掉。
 * 两个判据**各自独立注入**：都没接线时本函数的行为与旧版逐字相同。
 */
static uint8_t blk_candidate_verdict(const stfs_blk_alloc_ctx_t *ctx,
                                     uint64_t abs_first,
                                     uint64_t count)
{
    uint64_t i;
    uint8_t saw_unknown = 0u;

    for (i = 0u; i < count; i++) {
        uint8_t bad = 0u;
        uint8_t known = 0u;

        if (ctx->is_bad_cluster != NULL) {
            known = ctx->is_bad_cluster(ctx->bad_cookie, abs_first + i, &bad);
            if (known != 0u) {
                if (bad != 0u) {
                    return 1u;
                }
                continue;
            }
        }
        saw_unknown = 1u;   /* R2：未知**不得**当好；由调用处按旗标裁决 */
    }
    if (saw_unknown != 0u) {
        return 2u;
    }
    /* B10/J2：冷却裁决。未接线 ⇒ 直接跳过（旧行为一字不动）。 */
    if (ctx->is_cooling != NULL) {
        for (i = 0u; i < count; i++) {
            uint8_t cooling = 0u;
            uint8_t known = ctx->is_cooling(ctx->cooling_cookie, abs_first + i, &cooling);

            if (known == 0u) {
                return 4u;      /* 查不到 ⇒ fail-closed，不可发 */
            }
            if (cooling != 0u) {
                return 3u;      /* 仍在冷却 ⇒ 不可发 */
            }
        }
    }
    return 0u;
}

/**
 * next-fit 找一段连续 `count` 个空闲簇（顺序优先 + 自 `cursor` 起 + 回绕）。
 *
 * 为什么用取模扫描而不是"两段扫"：跨回绕点的连续段在两段扫里会被劈成两截，
 * 于是明明有连续空间却报"放不下"（假红）。取模扫描把回绕当成"同一个圆"，
 * 只有绕满一圈才判无解 ⇒ 判据与实际连续定义一致。
 * 被坏道/未知否决的候选按**整段**跳过：宁可少发一段，不可误发一簇。
 */
static stfs_blk_status_t blk_pick_run(stfs_blk_alloc_ctx_t *ctx,
                                      uint64_t count,
                                      uint64_t start_cursor,
                                      uint64_t *out_abs_first,
                                      uint8_t *out_saw_unknown)
{
    uint64_t total = ctx->total_clusters;
    uint64_t cursor = (start_cursor < total) ? start_cursor : 0u;
    uint64_t k = 0u;
    uint8_t allow_unknown =
        (uint8_t)((ctx->flags & STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD) != 0u ? 1u : 0u);

    while (k < total) {
        uint64_t idx = (cursor + k) % total;
        uint64_t run = 0u;
        uint64_t limit = total - k;
        uint8_t verdict;

        /* 不跨表尾回绕：发出区间必须是 [idx, idx+count) 的连续绝对区间
         * （对齐 blk_pick_run_rev 的「不跨 0 回绕」）。跨尾+头拼成一段会让
         * stfs_blk_code_set(at-first+i) 越过 2bit 码表并返回卷外的簇区间。 */
        if (limit > total - idx) {
            limit = total - idx;
        }

        if (stfs_blk_code_get(ctx, idx) != STFS_BLK_CODE_FREE) {
            k += 1u;
            continue;
        }
        /* ★b200：只须知道「连续空闲 >= count」；旧循环一直扫到**整段空闲的尽头**
         *   （新卷/1TB 上空闲段可达 244M 簇 ⇒ 每次 alloc 扫 244M 字节，128 次 8MiB 写 = 31B 次，
         *   正是 1TB 8.6MB/s vs 64G 83MB/s 的卷尺寸线性项）。扫到 count 即停，O(count)。 */
        while (run < limit && run < count &&
               stfs_blk_code_get(ctx, idx + run) == STFS_BLK_CODE_FREE) {
            run += 1u;
        }
        if (run >= count) {
            verdict = blk_candidate_verdict(ctx, ctx->first_cluster + idx, count);
            if (verdict == 0u) {
                *out_abs_first = ctx->first_cluster + idx;
                return STFS_BLK_OK;
            }
            if (verdict == 2u) {
                if (allow_unknown != 0u) {
                    /* 显式授权（人工确认）的降级：可用，但降级必须**可见**（P4）。 */
                    ctx->degraded_no_bad = 1u;
                    *out_abs_first = ctx->first_cluster + idx;
                    return STFS_BLK_OK;
                }
                ctx->reject_unknown_bad += 1u;
                *out_saw_unknown = 1u;
            } else if (verdict == 3u) {
                /* B10/J2：仍在冷却 ⇒ **只前进一簇**，不整段放弃。
                 *
                 * 为什么与坏簇的"整段跳过"不同：坏簇是**永久**否决，整段放弃是为了"宁可少发
                 * 一段、不可误发一簇"；冷却只是"现在还不可复用"，整段放弃会让一段长空闲区
                 * 因**头部**在冷却而整段不可用 —— 而整理刚释放的区间正是"一大段空闲、头部在
                 * 冷却"这种形态，那会变成可存性问题（明明有空间却报放不下），不是安全边界。
                 * 故这里按簇推进：冷却簇被逐个越过，其后的干净段照常可发。
                 * 跳过同样记账（跳过必须可见，与坏簇跳过同规）。 */
                ctx->cooling_skip_clusters += 1u;
                k += 1u;
                continue;
            } else if (verdict == 4u) {
                /* 冷却判据"查不到" ⇒ fail-closed。注意**不**置 `out_saw_unknown`：
                 * 那个出参是"坏道判据不可用"的语义（调用处据此报 BAD_CLUSTER），
                 * 把冷却的未知塞进去会让调用方把"没接冷却表"误读成"有坏簇"。
                 * 本事实由 `stfs_blk_alloc_cooling_diag()` 的 `out_unknown_rejects` 暴露。 */
                ctx->cooling_unknown_reject += 1u;
                k += 1u;
                continue;
            } else {
                ctx->bad_skip_clusters += run;   /* 跳过也要记账（透明） */
                /* 坏簇是永久否决：整段连续空闲区一起跳过（不能只越过 count 簇后又在同一空闲段里
                 * 另起一段发出）。R2 判据：唯一空闲段里含坏簇 ⇒ 本次 reserve 必须 NO_FREE。 */
                while (k < total &&
                       stfs_blk_code_get(ctx, (cursor + k) % total) == STFS_BLK_CODE_FREE) {
                    k += 1u;
                }
                continue;
            }
        }
        k += run;                        /* 整段（含不够长/被否决的）跳过 */
        if (idx + run < total && k < total) {
            k += 1u;                     /* 跳过紧邻的那个"非空闲"簇 */
        }
    }
    return STFS_BLK_ERR_NO_FREE;
}

/**
 * 反向 next-fit：从 start_cursor 起向低地址找连续 count 个空闲簇（小请求专用）。
 *
 * 与 `blk_pick_run` 同一套候选判据（坏道/未知/冷却/授权降级）；不同处只是取段顺序：
 * 高端向下、取扫描到的第一段空闲里的**最高 count 簇**，绝不跨 0 回绕点拼段。
 * 目的：小请求（映射块/元数据 COW ≤16 簇）固定在高端向下消耗，不把大请求（文件数据，
 *   257 簇/1MiB）在低端向上的连续 frontier 切碎 —— 释放被 cooling/soft 钉住期间尤其重要。
 */
static stfs_blk_status_t blk_pick_run_rev(stfs_blk_alloc_ctx_t *ctx,
                                          uint64_t count,
                                          uint64_t start_cursor,
                                          uint64_t *out_abs_first,
                                          uint8_t *out_saw_unknown)
{
    uint64_t total = ctx->total_clusters;
    uint64_t cursor;
    uint64_t k = 0u;
    uint8_t allow_unknown =
        (uint8_t)((ctx->flags & STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD) != 0u ? 1u : 0u);

    if (total == 0u || count == 0u || count > total) {
        return STFS_BLK_ERR_NO_FREE;
    }
    cursor = (start_cursor < total) ? start_cursor : (total - 1u);
    while (k < total) {
        uint64_t idx = (cursor + total - (k % total)) % total;
        uint64_t run = 0u;
        uint64_t limit = total - k;
        uint64_t start;
        uint8_t verdict;

        if (stfs_blk_code_get(ctx, idx) != STFS_BLK_CODE_FREE) {
            k += 1u;
            continue;
        }
        if (limit > idx + 1u) {
            limit = idx + 1u;           /* 不跨 0 回绕：发出的必须是一个连续绝对区间 */
        }
        while (run < limit && run < count &&
               stfs_blk_code_get(ctx, idx - run) == STFS_BLK_CODE_FREE) {
            run += 1u;
        }
        if (run >= count) {
            start = idx - count + 1u;   /* 取这段空闲的最高 count 簇（离低端数据 frontier 最远） */
            verdict = blk_candidate_verdict(ctx, ctx->first_cluster + start, count);
            if (verdict == 0u) {
                *out_abs_first = ctx->first_cluster + start;
                return STFS_BLK_OK;
            }
            if (verdict == 2u) {
                if (allow_unknown != 0u) {
                    ctx->degraded_no_bad = 1u;
                    *out_abs_first = ctx->first_cluster + start;
                    return STFS_BLK_OK;
                }
                ctx->reject_unknown_bad += 1u;
                *out_saw_unknown = 1u;
            } else if (verdict == 3u) {
                ctx->cooling_skip_clusters += 1u;
                k += 1u;
                continue;
            } else if (verdict == 4u) {
                ctx->cooling_unknown_reject += 1u;
                k += 1u;
                continue;
            } else {
                ctx->bad_skip_clusters += run;
                /* 同正向：坏簇否决整个连续空闲段（不只越过 count 簇，免得换一段起点继续发）。 */
                while (k < total) {
                    uint64_t sk = (cursor + total - (k % total)) % total;
                    if (stfs_blk_code_get(ctx, sk) != STFS_BLK_CODE_FREE) { break; }
                    k += 1u;
                }
                continue;
            }
        }
        k += run;
        if (k < total) {
            k += 1u;
        }
    }
    return STFS_BLK_ERR_NO_FREE;
}

stfs_blk_status_t stfs_blk_alloc_reserve(stfs_blk_alloc_ctx_t *ctx,
                                         uint64_t cluster_count,
                                         uint32_t purpose,
                                         uint64_t *out_first_cluster)
{
    uint8_t allowed = 0u;
    uint8_t saw_unknown = 0u;
    uint8_t reserve_enabled;
    uint64_t at = 0u;
    uint64_t i;
    stfs_blk_status_t st;

    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC || out_first_cluster == NULL) {
        return STFS_BLK_ERR_BADARG;
    }
    if (cluster_count == 0u) {
        return STFS_BLK_ERR_BADARG;
    }
    if (purpose != STFS_BLK_ALLOC_PURPOSE_NORMAL &&
        purpose != STFS_BLK_ALLOC_PURPOSE_EMERGENCY) {
        return STFS_BLK_ERR_BADARG;   /* RECLAIM 不是"发出"的用途：不猜 */
    }
    if (ctx->sealed == 0u) {
        return STFS_BLK_ERR_NOT_READY;   /* R7：先 seal 后 reserve，绝不发未重建的簇 */
    }
    if (cluster_count > ctx->total_clusters) {
        ctx->reserve_fail_no_space += 1u;
        return STFS_BLK_ERR_NO_FREE;   /* 如实"放不下"（不是"越额"） */
    }

    /* 紧急保留闸门：**复用** alloc.c 的既有 5% 判据，不复制第二套口径。
     * NORMAL ⇒ 不得越过保留线；EMERGENCY ⇒ 显式借用（reserve_enabled = 0）。 */
    reserve_enabled = (uint8_t)((purpose == STFS_BLK_ALLOC_PURPOSE_EMERGENCY) ? 0u : 1u);
    st = stfs_alloc_reserve_check(ctx->used_total, ctx->total_clusters,
                                 cluster_count, reserve_enabled, &allowed);
    if (st != STFS_BLK_OK) {
        if (st == STFS_BLK_ERR_NO_FREE) {
            ctx->reserve_fail_no_space += 1u;
        }
        return st;
    }
    if (allowed == 0u) {
        ctx->reserve_fail_no_space += 1u;
        return STFS_BLK_ERR_NO_FREE;
    }

    if (cluster_count <= (uint64_t)STFS_BLK_SMALL_REQUEST_MAX &&
        (ctx->flags & STFS_BLK_ALLOC_FLAG_SMALL_HIGH) != 0u) {
        st = blk_pick_run_rev(ctx, cluster_count, ctx->small_cursor, &at, &saw_unknown);
    } else {
        const uint64_t start = (cluster_count <= (uint64_t)STFS_BLK_SMALL_REQUEST_MAX)
                                   ? ctx->small_cursor : ctx->cursor;

        st = blk_pick_run(ctx, cluster_count, start, &at, &saw_unknown);
    }
    if (st != STFS_BLK_OK) {
        if (saw_unknown != 0u) {
            /* 有候选、但判据"查不到"且未获授权 ⇒ 如实报"判据不可用"，不冒充"放不下"。 */
            return STFS_BLK_ERR_BAD_CLUSTER;
        }
        ctx->reserve_fail_no_space += 1u;
        return STFS_BLK_ERR_NO_FREE;
    }

    for (i = 0u; i < cluster_count; i++) {
        stfs_blk_code_set(ctx, at - ctx->first_cluster + i, STFS_BLK_CODE_RESERVED);
    }
    ctx->used_total += cluster_count;
    ctx->reserved_total += cluster_count;
    if (cluster_count <= (uint64_t)STFS_BLK_SMALL_REQUEST_MAX &&
        (ctx->flags & STFS_BLK_ALLOC_FLAG_SMALL_HIGH) != 0u) {
        const uint64_t rel = at - ctx->first_cluster;

        /* 反向游标：下一次从本次发出的最低簇之下一簇继续向低扫（0 之下绕回末端）。 */
        ctx->small_cursor = (rel == 0u) ? (ctx->total_clusters - 1u) : (rel - 1u);
    } else if (cluster_count <= (uint64_t)STFS_BLK_SMALL_REQUEST_MAX) {
        ctx->small_cursor = ((at - ctx->first_cluster) + cluster_count) % ctx->total_clusters;
    } else {
        ctx->cursor = ((at - ctx->first_cluster) + cluster_count) % ctx->total_clusters;
    }
    *out_first_cluster = at;
    return STFS_BLK_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * 放置偏好：`place_hint` 在分配器侧的落点（见公开头「放置偏好」一段）
 *
 * 只加两件事：**近邻选段** + **带偏好的发出**。旧入口 `stfs_blk_alloc_reserve`
 * 一行未改 —— 没给偏好时本面直接调到它，返回码/簇号/cursor/计数器因此逐项相同。
 * ══════════════════════════════════════════════════════════════════════ */

/** 两个**相对下标**在环上的最短距离（簇）。 */
static uint64_t blk_ring_distance(uint64_t total, uint64_t a, uint64_t b)
{
    uint64_t d = (a >= b) ? (a - b) : (b - a);

    return (d <= total / 2u) ? d : (total - d);
}

/**
 * 近邻选段：在**能通过同一套裁决**的候选里取离 `near_idx` 最近的一段。
 *
 * 与 `blk_pick_run` 的关系 = 同一套候选规则、不同的取用顺序：
 * 那边从 `cursor` 起取第一段够长的（next-fit），这边取全局距离最小的（nearest-fit）。
 * 裁决（坏道 / 未知 / 冷却）逐条复用 `blk_candidate_verdict`，不写第二份口径。
 *
 * 段不跨可分配区尾：与旧路径同一条硬约束（发出的必须是一个**连续绝对区间**），
 * 所以段长上限是 `total - idx`，而不是"绕一圈"。
 *
 * 记账：本函数**不动**任何计数器 —— 探测不是发出（公开头"记账口径"）。
 * 采纳时才由调用处按旧路径同一套迁移写码表与计数。
 */
static stfs_blk_status_t blk_pick_run_near(stfs_blk_alloc_ctx_t *ctx,
                                           uint64_t count,
                                           uint64_t near_idx,
                                           uint64_t *out_idx,
                                           uint8_t *out_saw_unknown,
                                           uint8_t *out_degraded)
{
    uint64_t total = ctx->total_clusters;
    uint64_t best_idx = 0u;
    uint64_t best_d = 0u;
    uint8_t  have_best = 0u;
    uint8_t  best_degraded = 0u;
    uint8_t  saw_unknown = 0u;
    uint8_t  allow_unknown =
        (uint8_t)((ctx->flags & STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD) != 0u ? 1u : 0u);
    uint64_t idx;

    for (idx = 0u; idx < total; idx++) {
        uint64_t run = 0u;
        uint64_t a;

        if (stfs_blk_code_get(ctx, idx) != STFS_BLK_CODE_FREE) {
            continue;
        }
        if (idx != 0u && stfs_blk_code_get(ctx, idx - 1u) == STFS_BLK_CODE_FREE) {
            continue;        /* 不是段起点：整段只在起点处算一次 */
        }
        while (run < total - idx &&
               stfs_blk_code_get(ctx, idx + run) == STFS_BLK_CODE_FREE) {
            run += 1u;
        }
        if (run < count) {
            continue;
        }
        /* 段内逐簇换锚（与旧路径同规则：坏簇整段放弃 / 冷却与未知只前进一簇） */
        for (a = idx; run >= count; a += 1u, run -= 1u) {
            uint8_t verdict = blk_candidate_verdict(ctx, ctx->first_cluster + a, count);

            if (verdict == 0u || (verdict == 2u && allow_unknown != 0u)) {
                uint64_t d = blk_ring_distance(total, a, near_idx);

                if (have_best == 0u || d < best_d) {
                    best_d = d;
                    best_idx = a;
                    best_degraded = (uint8_t)((verdict == 2u) ? 1u : 0u);
                    have_best = 1u;
                }
                break;
            }
            if (verdict == 1u) {
                break;                   /* 含坏簇：整段放弃（与旧路径同，且不记账） */
            }
            if (verdict == 2u) {
                saw_unknown = 1u;        /* 未知且未授权：整段放弃 */
                break;
            }
        }
    }
    if (out_saw_unknown != NULL) {
        *out_saw_unknown = saw_unknown;
    }
    if (out_degraded != NULL) {
        *out_degraded = best_degraded;
    }
    if (have_best == 0u) {
        return STFS_BLK_ERR_NO_FREE;
    }
    *out_idx = best_idx;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_blk_alloc_reserve_place(stfs_blk_alloc_ctx_t *ctx,
                                              uint64_t cluster_count,
                                              uint32_t purpose,
                                              const stfs_blk_place_pref_t *pref,
                                              stfs_blk_place_result_t *out,
                                              uint64_t *out_first_cluster)
{
    uint8_t  allowed = 0u;
    uint8_t  saw_unknown = 0u;
    uint8_t  degraded = 0u;
    uint8_t  found_candidate = 0u;
    uint8_t  has_pref = 0u;
    uint64_t near_idx = 0u;
    uint64_t pick_idx = 0u;
    uint64_t at = 0u;
    uint64_t d = 0u;
    uint64_t i;
    stfs_blk_status_t st;

    if (out != NULL) {
        out->first_cluster = 0u;
        out->distance = 0u;
        out->adopted = 0u;
        out->why = STFS_BLK_PLACE_WHY_NO_PREF;
    }
    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC || out_first_cluster == NULL) {
        return STFS_BLK_ERR_BADARG;
    }
    if (pref != NULL && (pref->set > 1u || pref->reserved0 != 0u)) {
        return STFS_BLK_ERR_BADARG;     /* 保留位 / 不认识的 set：不猜 */
    }
    /* 参照簇只有落在可分配区内才谈得上"远近"；否则按 RANGE 如实报，走旧面。 */
    if (pref != NULL && pref->set != 0u && ctx->total_clusters != 0u &&
        pref->near_cluster >= ctx->first_cluster &&
        (pref->near_cluster - ctx->first_cluster) < ctx->total_clusters) {
        near_idx = pref->near_cluster - ctx->first_cluster;
        has_pref = 1u;
    }
    if (has_pref == 0u) {
        st = stfs_blk_alloc_reserve(ctx, cluster_count, purpose, &at);
        if (st == STFS_BLK_OK) {
            *out_first_cluster = at;
            if (out != NULL) {
                out->first_cluster = at;
                out->why = (pref != NULL && pref->set != 0u) ? STFS_BLK_PLACE_WHY_RANGE
                                                             : STFS_BLK_PLACE_WHY_NO_PREF;
            }
        }
        return st;
    }
    /* 与旧面同值的参数/状态闸门（这几条旧面也不记账，故就地报）。 */
    if (cluster_count == 0u) {
        return STFS_BLK_ERR_BADARG;
    }
    if (purpose != STFS_BLK_ALLOC_PURPOSE_NORMAL &&
        purpose != STFS_BLK_ALLOC_PURPOSE_EMERGENCY) {
        return STFS_BLK_ERR_BADARG;
    }
    if (ctx->sealed == 0u) {
        return STFS_BLK_ERR_NOT_READY;
    }
    /* 容量与紧急保留线：**复用旧面同一个判据**；不满足就交给旧面去报（含记账）。 */
    if (cluster_count <= ctx->total_clusters) {
        st = stfs_alloc_reserve_check(ctx->used_total, ctx->total_clusters, cluster_count,
                                      1u, &allowed);
        if (st != STFS_BLK_OK) {
            allowed = 0u;
        }
    }
    if (allowed != 0u) {
        st = blk_pick_run_near(ctx, cluster_count, near_idx, &pick_idx, &saw_unknown, &degraded);
        if (st == STFS_BLK_OK) {
            found_candidate = 1u;
            d = blk_ring_distance(ctx->total_clusters, pick_idx, near_idx);
            if (pref->max_distance == 0u || d <= pref->max_distance) {
                /* 采纳：状态迁移与计数**与旧面同一套**（不给第二份口径） */
                at = ctx->first_cluster + pick_idx;
                for (i = 0u; i < cluster_count; i++) {
                    stfs_blk_code_set(ctx, pick_idx + i, STFS_BLK_CODE_RESERVED);
                }
                ctx->used_total += cluster_count;
                ctx->reserved_total += cluster_count;
                ctx->cursor = (pick_idx + cluster_count) % ctx->total_clusters;
                if (degraded != 0u) {
                    ctx->degraded_no_bad = 1u;   /* P4：降级必须可见 */
                }
                *out_first_cluster = at;
                if (out != NULL) {
                    out->first_cluster = at;
                    out->distance = d;
                    out->adopted = 1u;
                    out->why = STFS_BLK_PLACE_WHY_NONE;
                }
                return STFS_BLK_OK;
            }
        }
    }
    /* 未采纳（距离超限 / 附近没有可发段 / 窗口不放）：**不失败** ——
     * 退回旧面照常发一段，把成因与实际距离报清（"建议没满足" ≠ "分配失败"）。 */
    st = stfs_blk_alloc_reserve(ctx, cluster_count, purpose, &at);
    if (st == STFS_BLK_OK) {
        *out_first_cluster = at;
    }
    if (st == STFS_BLK_OK && out != NULL) {
        out->first_cluster = at;
        out->distance = blk_ring_distance(ctx->total_clusters, at - ctx->first_cluster, near_idx);
        out->adopted = 0u;
        out->why = (found_candidate != 0u) ? STFS_BLK_PLACE_WHY_DISTANCE
                                           : STFS_BLK_PLACE_WHY_NO_CANDIDATE;
    }
    return st;
}

stfs_blk_status_t stfs_blk_alloc_release(stfs_blk_alloc_ctx_t *ctx,
                                         uint64_t first_cluster,
                                         uint64_t cluster_count)
{
    uint64_t base;
    uint64_t i;

    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC) {
        return STFS_BLK_ERR_BADARG;
    }
    if (ctx->sealed == 0u) {
        return STFS_BLK_ERR_NOT_READY;
    }
    if (stfs_blk_range_ok(ctx, first_cluster, cluster_count) == 0u) {
        return STFS_BLK_ERR_RANGE;
    }
    base = first_cluster - ctx->first_cluster;
    /* 预检：只有**本会话已发出**的区间才可归还（未持有 / 重复释放 / 保留区一律报错）。 */
    for (i = 0u; i < cluster_count; i++) {
        if (stfs_blk_code_get(ctx, base + i) != STFS_BLK_CODE_RESERVED) {
            return STFS_BLK_ERR_NOT_HELD;   /* 不静默成功（§9.2 的 `release` 行） */
        }
    }
    for (i = 0u; i < cluster_count; i++) {
        stfs_blk_code_set(ctx, base + i, STFS_BLK_CODE_FREE);
    }
    ctx->used_total -= cluster_count;
    ctx->released_total += cluster_count;
    if (base < ctx->cursor) {
        ctx->cursor = base;   /* 归还的洞优先复用：顺序写 ⇒ 段数尽量少 */
    }
    if ((ctx->flags & STFS_BLK_ALLOC_FLAG_SMALL_HIGH) != 0u) {
        if (ctx->total_clusters != 0u && base + cluster_count - 1u > ctx->small_cursor) {
            ctx->small_cursor = base + cluster_count - 1u;   /* 反向游标：洞在游标上方 ⇒ 直接回头复用 */
        }
    } else if (base < ctx->small_cursor) {
        ctx->small_cursor = base;
    }
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_blk_alloc_hold(stfs_blk_alloc_ctx_t *ctx,
                                      uint64_t first_cluster,
                                      uint64_t cluster_count,
                                      uint32_t purpose)
{
    uint64_t base;
    uint64_t i;
    uint64_t newly_used = 0u;

    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC) {
        return STFS_BLK_ERR_BADARG;
    }
    if (ctx->sealed == 0u) {
        return STFS_BLK_ERR_NOT_READY;
    }
    if (purpose != STFS_BLK_ALLOC_PURPOSE_NORMAL &&
        purpose != STFS_BLK_ALLOC_PURPOSE_EMERGENCY &&
        purpose != STFS_BLK_ALLOC_PURPOSE_RECLAIM) {
        return STFS_BLK_ERR_BADARG;
    }
    if (stfs_blk_range_ok(ctx, first_cluster, cluster_count) == 0u) {
        return STFS_BLK_ERR_RANGE;
    }
    base = first_cluster - ctx->first_cluster;
    /* 预检①：与本会话**已持有**的区间重叠 ⇒ 两个权威 ⇒ 报错（§9.2 的 `hold` 行）。
     * 与"重建期登记为已用"的区间重叠是**合法**的：那正是回收通道（note_extent → hold）。 */
    for (i = 0u; i < cluster_count; i++) {
        uint8_t code = stfs_blk_code_get(ctx, base + i);

        if (code == STFS_BLK_CODE_RESERVED || code == STFS_BLK_CODE_HELD) {
            return STFS_BLK_ERR_OVERLAP;
        }
        if (code == STFS_BLK_CODE_FREE) {
            newly_used += 1u;
        }
    }
    /* 预检②：§8.2 候选③（可选的降级策略）——只有"本会话从未发出过任何簇"且
     * "该区间此前完全空闲"才允许 hold 复用；否则如实报 STATE，不退化成静默复用。 */
    if ((ctx->flags & STFS_BLK_ALLOC_FLAG_HOLD_ONLY_WHEN_VIRGIN) != 0u) {
        if (ctx->reserved_total != 0u || newly_used != cluster_count) {
            return STFS_BLK_ERR_STATE;
        }
    }
    for (i = 0u; i < cluster_count; i++) {
        stfs_blk_code_set(ctx, base + i, STFS_BLK_CODE_HELD);
    }
    ctx->used_total += newly_used;      /* 原本就是"已用"的簇不重复计数 */
    ctx->held_total += cluster_count;
    ctx->last_hold_purpose = purpose;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_blk_alloc_unhold(stfs_blk_alloc_ctx_t *ctx,
                                        uint64_t first_cluster,
                                        uint64_t cluster_count)
{
    uint64_t base;
    uint64_t i;

    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC) {
        return STFS_BLK_ERR_BADARG;
    }
    if (ctx->sealed == 0u) {
        return STFS_BLK_ERR_NOT_READY;
    }
    if (stfs_blk_range_ok(ctx, first_cluster, cluster_count) == 0u) {
        return STFS_BLK_ERR_RANGE;
    }
    base = first_cluster - ctx->first_cluster;
    for (i = 0u; i < cluster_count; i++) {
        if (stfs_blk_code_get(ctx, base + i) != STFS_BLK_CODE_HELD) {
            return STFS_BLK_ERR_NOT_HELD;   /* `unhold` 未持有 ⇒ 报错，不静默成功 */
        }
    }
    for (i = 0u; i < cluster_count; i++) {
        stfs_blk_code_set(ctx, base + i, STFS_BLK_CODE_FREE);
    }
    ctx->used_total -= cluster_count;
    ctx->held_total -= cluster_count;
    if (base < ctx->cursor) {
        ctx->cursor = base;
    }
    if ((ctx->flags & STFS_BLK_ALLOC_FLAG_SMALL_HIGH) != 0u) {
        if (ctx->total_clusters != 0u && base + cluster_count - 1u > ctx->small_cursor) {
            ctx->small_cursor = base + cluster_count - 1u;
        }
    } else if (base < ctx->small_cursor) {
        ctx->small_cursor = base;
    }
    return STFS_BLK_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * B10/J2 · 冷却判据的注入面（"没冷透的簇在 reserve 时不被发出"）
 *
 * 判词的**唯一实现点**仍是 `stfs_cooling_gate_eval()`（stfs_block_alloc.h）；本面只把它
 * 接进选簇路径，不在这里写第二份"冷透没冷透"的比较。
 * ══════════════════════════════════════════════════════════════════════ */

stfs_blk_status_t stfs_blk_alloc_set_cooling_probe(stfs_blk_alloc_ctx_t *ctx,
                                                   stfs_blk_cooling_query_fn probe,
                                                   void *cookie)
{
    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC) {
        return STFS_BLK_ERR_BADARG;
    }
    if (ctx->sealed == 0u) {
        /* R7：先 seal 后运行。重建期就接线会让人以为"重建也判过冷却"，那是假凭据。 */
        return STFS_BLK_ERR_NOT_READY;
    }
    ctx->is_cooling = probe;
    ctx->cooling_cookie = (probe != NULL) ? cookie : NULL;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_blk_alloc_cooling_diag(const stfs_blk_alloc_ctx_t *ctx,
                                              uint8_t *out_probe_set,
                                              uint64_t *out_skips,
                                              uint64_t *out_unknown_rejects)
{
    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC) {
        return STFS_BLK_ERR_BADARG;
    }
    if (out_probe_set != NULL) {
        *out_probe_set = (ctx->is_cooling != NULL) ? 1u : 0u;
    }
    if (out_skips != NULL) {
        *out_skips = ctx->cooling_skip_clusters;
    }
    if (out_unknown_rejects != NULL) {
        *out_unknown_rejects = ctx->cooling_unknown_reject;
    }
    return STFS_BLK_OK;
}
