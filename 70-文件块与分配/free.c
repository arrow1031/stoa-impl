/*
 * free.c — 包 70（文件块与分配）· 批 70-B
 * 删除即时回报（整块蒸发）+ 按 extent 批量回收 + 延迟释放状态机。
 *
 * 三个入口、三件事、互不越界：
 *   1) stfs_delete_mark      —— 即时步骤**只写一次主体状态**：不遍历子树、不查 extent 表、
 *                               不触碰簇状态表。待回收 extent 数只做记账（原样带出）。
 *                               规模无关：单次调用的工作量与该主体的 extent 数无关。⇒ AC-70.6
 *   2) stfs_reclaim_extents  —— 回收**按 extent 批量**下发：每个 extent 恰好一次落地调用，
 *                               绝不逐簇 ⇒ 批次数 == extent 数 ≪ 簇数（可被 trace 计数证伪）。⇒ AC-70.7
 *   3) stfs_delayed_release  —— 延迟释放状态机：只有"延迟释放"簇在释放条件满足后才转"空闲"。
 *                               条件未满足、区间越界、或区间里混入非延迟释放簇 ⇒ **一个簇都不放**。⇒ AC-70.8
 *
 * 权属边界：簇号、簇数、簇空间容量一律从入参来；本文件**不定义**任何簇 / 块几何常量，
 *   也不做容量换算（几何与换算归包 30）。批量落地由调用方钩子承担（将来经包 40 的公开面）。
 *
 * 纪律：无动态分配、无运行期断言、不含宿主头（只包含本包公开头）。
 */

#include "stfs_block_alloc.h"

/* ── 小工具：显式清零填充区（实现源不含宿主头，故不借 memset） ─────── */
static void stfs_free_clear_pad(uint8_t *pad, uint64_t n)
{
    uint64_t i;
    for (i = 0u; i < n; i++) {
        pad[i] = 0u;
    }
}

/* ══════════════════════════════════════════════════════════════════════
 * 1) 删除即时回报（整块蒸发）—— AC-70.6
 * ══════════════════════════════════════════════════════════════════════ */

stfs_blk_status_t stfs_delete_mark(const stfs_delete_request_t *req,
                                   stfs_delete_result_t *out)
{
    if (req == 0 || out == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->state_slot == 0 || req->state_slot->state == 0) {
        /* 没有主体状态槽就无处标记 ⇒ 明确报错，绝不假装"已删除" */
        return STFS_BLK_ERR_BADARG;
    }
    if (*req->state_slot->state != req->state_slot->expect) {
        /* 重复删除 / 已进入回收的主体：明确报错，不静默当成成功。
           注意本包**不解释**取值的含义（那是包 40 的词汇）：只比 expect。 */
        return STFS_BLK_ERR_STATE;
    }

    /* ↓↓ 即时步骤的**全部**工作：一次状态写 + 一次记账，无循环、无遍历 ↓↓ */
    *req->state_slot->state = req->state_slot->mark;

    out->marked          = 1u;
    out->subject         = req->subject;
    out->extents_pending = req->extents_pending;  /* 记账：留给批量回收阶段 */
    stfs_free_clear_pad(out->pad, (uint64_t)sizeof(out->pad));
    return STFS_BLK_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * 2) 按 extent 批量回收 —— AC-70.7
 * ══════════════════════════════════════════════════════════════════════ */

/* 整段预校验：任一 extent 非法 ⇒ 一次落地调用都不发（无部分生效、结果区未触碰）。
 * 越界判定用减法而不是加法，避免 first_cluster + cluster_count 回绕。 */
static stfs_blk_status_t stfs_reclaim_precheck(const stfs_reclaim_request_t *req,
                                               uint64_t *total_out)
{
    uint32_t i;
    uint64_t first;
    uint64_t count;
    uint64_t total = 0u;

    for (i = 0u; i < req->extent_count; i++) {
        first = req->extents[i].first_cluster;
        count = req->extents[i].cluster_count;

        if (count == 0u) {
            /* 空 extent 不是 extent：不静默跳过，明确报错 */
            return STFS_BLK_ERR_BADARG;
        }
        if (first >= req->cluster_capacity) {
            return STFS_BLK_ERR_RANGE;   /* 首簇已在簇空间之外 */
        }
        if (count > req->cluster_capacity - first) {
            return STFS_BLK_ERR_RANGE;   /* 尾簇越界：明确报错，不截断 */
        }
        if (total > (~(uint64_t)0) - count) {
            return STFS_BLK_ERR_RANGE;   /* 簇数累加溢出：明确报错，不截断 */
        }
        total += count;
    }

    *total_out = total;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_reclaim_extents(const stfs_reclaim_request_t *req,
                                       stfs_reclaim_result_t *out)
{
    uint32_t i;
    uint64_t total = 0u;
    uint64_t batches = 0u;
    stfs_blk_status_t st;

    if (req == 0 || out == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->sink == 0) {
        /* 没有落地钩子就没有"批量更新"可言：明确报错，不假装回收完成 */
        return STFS_BLK_ERR_BADARG;
    }
    if (req->extent_count == 0u) {
        /* 合法边界：空主体没有要回收的东西。批次数 0、簇数 0，如实回报。 */
        out->subject        = req->subject;
        out->batches        = 0u;
        out->clusters_total = 0u;
        return STFS_BLK_OK;
    }
    if (req->extents == 0) {
        return STFS_BLK_ERR_BADARG;
    }

    st = stfs_reclaim_precheck(req, &total);
    if (st != STFS_BLK_OK) {
        return st;   /* 整段校验失败：一次落地调用都不发，结果区未被触碰 */
    }

    /* 每个 extent 恰好一次批量落地调用 ⇒ 批次数 == extent 数，
       与簇数无关：逐簇实现会让这里变成 clusters_total 次，trace 计数即可证伪。 */
    for (i = 0u; i < req->extent_count; i++) {
        st = req->sink(req->sink_ctx,
                       req->extents[i].first_cluster,
                       req->extents[i].cluster_count);
        if (st != STFS_BLK_OK) {
            /* 钩子报告落地失败：原样透传为 SINK，不写结果区、不报假成功 */
            return STFS_BLK_ERR_SINK;
        }
        batches++;
    }

    out->subject        = req->subject;
    out->batches        = batches;
    out->clusters_total = total;
    return STFS_BLK_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * 3) 延迟释放状态机 —— AC-70.8 的释放侧
 * ══════════════════════════════════════════════════════════════════════ */

stfs_blk_status_t stfs_delayed_release(const stfs_release_request_t *req,
                                       stfs_release_result_t *out)
{
    uint64_t i;
    uint64_t end;

    if (req == 0 || out == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->states == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->cluster_count == 0u) {
        /* 区间簇数必须 ≥ 1：不把"放 0 个簇"当成成功 */
        return STFS_BLK_ERR_BADARG;
    }
    if (req->release_safe > 1u) {
        return STFS_BLK_ERR_BADARG;   /* 布尔入参只认 0 / 1，不猜 */
    }

    /* 区间越界：明确报错，不截断到表尾、也不部分生效 */
    if (req->first_cluster >= req->state_count) {
        return STFS_BLK_ERR_RANGE;
    }
    if (req->cluster_count > req->state_count - req->first_cluster) {
        return STFS_BLK_ERR_RANGE;
    }
    end = req->first_cluster + req->cluster_count;   /* 上式已保证不回绕 */

    /* 释放条件未满足（如父日志偏移尚未更新）：**一个簇都不放**，状态表一字未改 */
    if (req->release_safe == 0u) {
        return STFS_BLK_ERR_NOT_RELEASABLE;
    }

    /* 前置整段校验：区间里必须**全部**是"延迟释放"。混入"空闲"或"已用" ⇒
       一个簇都不放（否则会在中途留下半段已释放的脏状态）。 */
    for (i = req->first_cluster; i < end; i++) {
        if (req->states[i] != STFS_CLUSTER_DELAYED) {
            return STFS_BLK_ERR_STATE;
        }
    }

    /* 校验通过后一次性整段迁移：DELAYED → FREE */
    for (i = req->first_cluster; i < end; i++) {
        req->states[i] = STFS_CLUSTER_FREE;
    }

    out->first_cluster     = req->first_cluster;
    out->released_clusters = req->cluster_count;
    return STFS_BLK_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * 4) B10 追加：**带冷却闸门**的普通释放
 *
 * 与 3) 的关系：**DELAYED → FREE 的实现只有 3) 那一处**，本函数不重复它，
 * 只在放行之前先问闸门。所以"整理释放"与"普通释放"两条路径上，冷却判定走的
 * 是**同一个** `stfs_cooling_gate_eval()`（头文件里的唯一实现点），这里不再写
 * 第二份比较。
 *
 * 顺序（刻意的）：闸门 **先于** `release_safe`。
 *   · 冷透是物理前提；`release_safe == 1` 也**不许**绕过闸门；
 *   · 闸门说"没冷透" ⇒ `STFS_BLK_ERR_NOT_RELEASABLE`，状态表一字未改
 *     （这些簇本就该留在 DELAYED 里，等下一次冷透后再放）；
 *   · 闸门入参非法（阈值缺省等）⇒ 原样给 `BADARG`：既不是"冷透"也不是
 *     "没冷透"，是"闸门没给成"，不许含糊成前者。
 * 与 3) 一样，本函数**不**定义几何 / 容量常量，阈值与实测值一律从入参来。
 * ══════════════════════════════════════════════════════════════════════ */
stfs_blk_status_t stfs_delayed_release_cooled(const stfs_release_request_t *req,
                                              const stfs_cooling_gate_t *gate,
                                              stfs_release_result_t *out)
{
    uint8_t reusable = 0u;
    stfs_blk_status_t rc;

    if ((req == 0) || (gate == 0) || (out == 0)) {
        return STFS_BLK_ERR_BADARG;
    }

    /* 闸门本体（与整理释放路径**同一个函数**）。失败 ⇒ 不判"冷透"。 */
    rc = stfs_cooling_gate_eval(gate, &reusable);
    if (rc != STFS_BLK_OK) {
        return rc;
    }
    if (reusable == 0u) {
        return STFS_BLK_ERR_NOT_RELEASABLE;   /* 没冷透：一个簇都不放 */
    }

    /* 冷透 ⇒ 交给既有的状态机（`release_safe` / 区间 / 整段 DELAYED 校验，
     * 以及 DELAYED → FREE 的唯一实现）。旧面行为一字未动。 */
    return stfs_delayed_release(req, out);
}
