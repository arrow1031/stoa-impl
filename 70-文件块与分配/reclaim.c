/* reclaim.c — 包 70 批 70-E：预留回收（时间 ∧ 使用率，AC-70.13）
 *   两个条件**同时**满足才回收；只满足其一 ⇒ 一个簇都不回收并给出原因码。
 *   require_both == 0 是负对照入口（把"与"改成"或"）。
 * 本包不定义几何 / 容量常量：阈值与实测值一律从入参来。
 */
#include "stfs_block_alloc.h"

stfs_blk_status_t stfs_reserve_reclaim_eval(const stfs_reserve_reclaim_request_t *req,
                                            stfs_reserve_reclaim_result_t *out) {
    uint8_t time_ok;
    uint8_t usage_ok;
    uint8_t cond;

    if ((req == 0) || (out == 0)) return STFS_BLK_ERR_BADARG;
    if (req->require_both > 1u) return STFS_BLK_ERR_BADARG;
    if (req->reclaim_clusters > req->resident_clusters) return STFS_BLK_ERR_BADARG;

    time_ok  = (req->idle_ms >= req->idle_threshold_ms) ? 1u : 0u;
    usage_ok = (req->usage_ratio_permille < req->usage_threshold_permille) ? 1u : 0u;

    if (req->require_both) {
        cond = (time_ok && usage_ok) ? 1u : 0u;
    } else {
        cond = (time_ok || usage_ok) ? 1u : 0u;
    }

    out->idle_ms = req->idle_ms;
    out->idle_threshold_ms = req->idle_threshold_ms;
    out->usage_ratio_permille = req->usage_ratio_permille;
    out->usage_threshold_permille = req->usage_threshold_permille;
    out->time_ok = time_ok;
    out->usage_ok = usage_ok;
    out->pad = 0;
    out->reclaimed = cond;
    out->reclaimed_clusters = cond ? req->reclaim_clusters : 0u;

    if (time_ok && usage_ok)      out->reason = STFS_RESERVE_RECLAIM_BOTH;
    else if (time_ok)             out->reason = STFS_RESERVE_RECLAIM_TIME_ONLY;
    else if (usage_ok)            out->reason = STFS_RESERVE_RECLAIM_USAGE_ONLY;
    else                          out->reason = STFS_RESERVE_RECLAIM_NONE;
    return STFS_BLK_OK;
}
