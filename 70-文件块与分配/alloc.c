/*
 * alloc.c — 包 70（文件块与分配）· 批 70-B
 * 分配侧簇状态判定：只从"空闲"取，**绝不使用**"延迟释放"状态的簇（AC-70.8）。
 *
 * 口径：
 *   - 判定入口 stfs_alloc_cluster_usable 把"这个簇能否用于新写入"做成
 *     可直接调用的函数（不是注释约定），可被测试以负对照直接打。
 *   - 选择入口 stfs_alloc_pick 从 start_cluster 起扫描状态表，跳过"已用"与
 *     "延迟释放"，只返回"空闲"簇；扫不到就明确报 NO_FREE，不静默返回 0 号簇。
 *   - 失败路径一律**不写结果区**（无部分结果、无副作用）。
 *
 * 权属边界：簇号空间 / 容量 / 簇几何归包 30、40；本文件只在入参里接收状态表
 *   指针、表容量与簇号，不定义几何常量、不做容量换算。
 *
 * 纪律：无动态分配、无运行期断言、不含宿主头。
 */

#include "stfs_block_alloc.h"

stfs_blk_status_t stfs_alloc_cluster_usable(stfs_cluster_state_t state,
                                            uint8_t *usable_out)
{
    if (usable_out == 0) {
        return STFS_BLK_ERR_BADARG;
    }

    /* 唯一合法来源：空闲。 */
    if (state == STFS_CLUSTER_FREE) {
        *usable_out = 1u;
        return STFS_BLK_OK;
    }

    /* 延迟释放：已删除但释放条件未满足 ⇒ 新写入绝不可占用（AC-70.8 的核心）。 */
    if (state == STFS_CLUSTER_DELAYED) {
        *usable_out = 0u;
        return STFS_BLK_OK;
    }

    if (state == STFS_CLUSTER_USED) {
        *usable_out = 0u;
        return STFS_BLK_OK;
    }

    /* 未知状态：不猜成"空闲"、不猜成"已用"，明确报错；结果区一字未改 */
    return STFS_BLK_ERR_BADARG;
}

stfs_blk_status_t stfs_alloc_pick(const stfs_alloc_pick_request_t *req,
                                  stfs_alloc_pick_result_t *out)
{
    uint64_t i;
    uint8_t usable;
    stfs_blk_status_t st;

    if (req == 0 || out == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->states == 0 || req->state_count == 0u) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->start_cluster >= req->state_count) {
        /* 起点已在簇空间之外：扫不到任何空闲簇，明确报错（不截断到 0 号簇） */
        return STFS_BLK_ERR_NO_FREE;
    }

    for (i = req->start_cluster; i < req->state_count; i++) {
        st = stfs_alloc_cluster_usable(req->states[i], &usable);
        if (st != STFS_BLK_OK) {
            return st;   /* 表里出现未知状态：原样上抛，不吞 */
        }
        if (usable != 0u) {
            out->cluster = i;
            out->scanned = i - req->start_cluster + 1u;
            return STFS_BLK_OK;
        }
    }

    /* 扫到表尾都没有空闲簇；结果区未被触碰，调用方不会拿到伪造的簇号 */
    return STFS_BLK_ERR_NO_FREE;
}

/* ══════════════════════════════════════════════════════════════════════
 * 批 70-C · AC-70.9：紧急保留 5% + 达 95% 返回 NO_SPACE
 *
 * 规范原文：常规写入不占用紧急保留；达 95% 时返回 NO_SPACE。
 *
 * 口径：
 *   - 紧急保留 = ceil(容量簇数 * 5 / 100)，常规写入不得占用。
 *   - 常规写入可用上限 = 容量簇数 - 紧急保留（即容量的 95% 向下取整）。
 *   - 分配前检查：若 (已用簇数 + 本次请求簇数) > 可用上限，则返回 NO_SPACE。
 *     本实现以已有错误码 STFS_BLK_ERR_NO_FREE 表达 NO_SPACE 语义，不新增枚举值。
 *   - reserve_enabled == 0 时关闭保留（负对照入口），此时上限 = 整个容量。
 *
 * 权属边界：容量簇数、已用簇数、请求簇数一律从入参来，本函数不定义几何常量、
 *   不做 LBN 换算（归包 30）。保留比例（5%）是规范给定的策略参数，不是几何常量。
 *
 * 失败路径：入参非法返回 BADARG；空间不足返回 NO_FREE（NO_SPACE 语义）；
 *   成功时 allowed_out 写 1 或 0，绝不部分生效。
 * ══════════════════════════════════════════════════════════════════════ */

stfs_blk_status_t stfs_alloc_reserve_check(uint64_t used_clusters,
                                           uint64_t capacity_clusters,
                                           uint64_t request_clusters,
                                           uint8_t  reserve_enabled,
                                           uint8_t *allowed_out)
{
    uint64_t limit;
    uint64_t reserve;
    uint64_t used_after;

    if (allowed_out == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (capacity_clusters == 0u) {
        return STFS_BLK_ERR_BADARG;   /* 零容量：不猜、不吞 */
    }
    if (used_clusters > capacity_clusters) {
        return STFS_BLK_ERR_BADARG;   /* 已用超过容量：状态不自洽 */
    }
    if (reserve_enabled > 1u) {
        return STFS_BLK_ERR_BADARG;   /* 布尔入参只认 0 / 1，不猜 */
    }

    /* 请求 0 簇：无实际占用，总是允许。 */
    if (request_clusters == 0u) {
        *allowed_out = 1u;
        return STFS_BLK_OK;
    }

    if (reserve_enabled != 0u) {
        /* 保留簇数 = ceil(容量 * 5 / 100)。
         * 整数向上取整：ceil(a / b) = (a + b - 1) / b。
         * 先做乘法溢出检查：容量 * 5 不得回绕。 */
        if (capacity_clusters > (~(uint64_t)0) / 5u) {
            return STFS_BLK_ERR_BADARG;   /* 容量过大导致乘法溢出 */
        }
        reserve = (capacity_clusters * 5u + 99u) / 100u;  /* ceil(容量 * 5%) */
        if (reserve > capacity_clusters) {
            reserve = capacity_clusters;  /* 容量极小：全部保留，常规写入可用 0 簇 */
        }
        limit = capacity_clusters - reserve;  /* 常规写入可用上限 */
    } else {
        limit = capacity_clusters;  /* 负对照：关闭保留，上限即整个容量 */
    }

    /* used + request 溢出检查：不做回绕后的截断 */
    if (request_clusters > (~(uint64_t)0) - used_clusters) {
        return STFS_BLK_ERR_BADARG;
    }
    used_after = used_clusters + request_clusters;

    if (used_after > limit) {
        /* 越过保留线（或关闭保留时的容量线）：常规写入一律 NO_SPACE。
         * 注意：恰好等于 limit 是允许的（"最多用到 95%"），只有严格大于才拒绝。 */
        *allowed_out = 0u;
        return STFS_BLK_ERR_NO_FREE;  /* NO_SPACE 语义：常规写入不得占用紧急保留 */
    }

    *allowed_out = 1u;
    return STFS_BLK_OK;
}
