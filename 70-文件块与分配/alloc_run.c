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
                                      uint64_t *out_abs_first,
                                      uint8_t *out_saw_unknown)
{
    uint64_t total = ctx->total_clusters;
    uint64_t cursor = (ctx->cursor < total) ? ctx->cursor : 0u;
    uint64_t k = 0u;
    uint8_t allow_unknown =
        (uint8_t)((ctx->flags & STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD) != 0u ? 1u : 0u);

    while (k < total) {
        uint64_t idx = (cursor + k) % total;
        uint64_t run = 0u;
        uint64_t limit = total - k;
        uint8_t verdict;

        if (stfs_blk_code_get(ctx, idx) != STFS_BLK_CODE_FREE) {
            k += 1u;
            continue;
        }
        while (run < limit &&
               stfs_blk_code_get(ctx, (cursor + k + run) % total) == STFS_BLK_CODE_FREE) {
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
            }
        }
        k += run;                        /* 整段（含不够长/被否决的）跳过 */
        if (k < total) {
            k += 1u;                     /* 跳过紧邻的那个"非空闲"簇 */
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

    st = blk_pick_run(ctx, cluster_count, &at, &saw_unknown);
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
    ctx->cursor = ((at - ctx->first_cluster) + cluster_count) % ctx->total_clusters;
    *out_first_cluster = at;
    return STFS_BLK_OK;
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