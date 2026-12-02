/*
 * grow.c — 包 70（文件块与分配）· 批 70-A
 * 增长三档判定：就地扩展 / 占用间隔 / 迁移（或按 WriteMode 拒绝）。
 *
 * 三档口径（对应 AC-70.1 ~ AC-70.4）：
 *   档 1  预留内              → 就地扩展，migrated == 0
 *   档 2  预留用尽、间隔足够  → 占用间隔，仍 migrated == 0
 *   档 3  间隔不足            → **按调用方给定的 WriteMode 执行，不自行升级**：
 *                              IN_PLACE_ONLY ⇒ 明确失败，绝不产生迁移副作用；
 *                              ALLOW_MIGRATE ⇒ 迁移，回报 migrated 与 new_subject。
 *
 * 权属边界：簇大小 / 块几何 / 容量换算 / LBN 换算**属于包 30**。
 *   本文件只在入参里接收 cluster_size，并仅用它为新位置的预留做对齐，
 *   不定义、不复刻任何几何常量或换算公式。
 *
 * 纪律：无动态分配、无运行期（大小写敏感的 a-ssert 类）检查、不含宿主头。
 */

#include "stfs_block_alloc.h"

stfs_blk_status_t stfs_grow_eval(const stfs_grow_request_t *req,
                                 stfs_grow_result_t *out)
{
    uint64_t req_bytes;
    uint64_t cur_bytes;
    uint64_t reserved;
    uint64_t gap;
    uint64_t cap;
    uint64_t unit;
    uint64_t rem;
    uint64_t pad;
    uint64_t aligned;

    /* ── 入参校验：所有失败路径都有明确返回码，不静默吞 ─────────── */
    if (req == 0 || out == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (req->cluster_size == 0u) {
        /* 簇大小由包 30 提供；0 视为非法入参（不猜默认值） */
        return STFS_BLK_ERR_BADARG;
    }

    cur_bytes = req->current_bytes;
    req_bytes = req->requested_bytes;
    reserved  = req->reserved_bytes;
    gap       = req->gap_bytes;

    if (req_bytes <= cur_bytes) {
        return STFS_BLK_ERR_NOT_GROWING;  /* 不是增长请求 */
    }

    /* ── 档 1：预留内 → 就地扩展（未迁移） ───────────────────────── */
    if (req_bytes <= reserved) {
        out->action             = STFS_GROW_IN_PLACE;
        out->migrated           = 0u;
        out->subject            = req->subject;
        out->new_subject        = req->subject;   /* 就地：主体标识不变 */
        out->new_bytes          = req_bytes;
        out->new_reserved_bytes = reserved;
        return STFS_BLK_OK;
    }

    /* ── 档 2：预留用尽但紧随间隔足够 → 占用间隔（仍未迁移） ─────── */
    /* cap = reserved + gap，带溢出保护：溢出即明确报错，不截断而不报错 */
    cap = reserved;
    if (gap > (~(uint64_t)0) - cap) {
        return STFS_BLK_ERR_BADARG;
    }
    cap = cap + gap;

    if (req_bytes <= cap) {
        out->action             = STFS_GROW_USE_GAP;
        out->migrated           = 0u;
        out->subject            = req->subject;
        out->new_subject        = req->subject;   /* 占用间隔：主体标识不变 */
        out->new_bytes          = req_bytes;
        out->new_reserved_bytes = req_bytes;
        return STFS_BLK_OK;
    }

    /* ── 档 3：间隔不足 → 按调用方给定的 WriteMode 执行，不自行升级 ──
     * D-70 严格化：写模式取值与冻结 API **逐值等同**（见 `stfs_block_alloc.h` 的
     * `STFS_BLK_WRITE_*`）。DEFAULT 按"块内预留增长规则"同样**不迁移**；
     * ALLOW_SPLIT / APPEND 超出本包模型 ⇒ 显式 BADARG，不猜、不吞。 */
    if (req->mode == STFS_BLK_WRITE_IN_PLACE_ONLY || req->mode == STFS_BLK_WRITE_DEFAULT) {
        /* 禁止迁移：明确失败，且此处尚未写过 out，故无任何迁移副作用 */
        return STFS_BLK_ERR_IN_PLACE_ONLY;
    }
    if (req->mode != STFS_BLK_WRITE_ALLOW_MIGRATION) {
        return STFS_BLK_ERR_BADARG;   /* 未知 / 超出本包模型的 WriteMode：不猜、不吞 */
    }
    if (req->has_migrate_candidate == 0u) {
        return STFS_BLK_ERR_NO_TARGET;  /* 需要迁移却没有候选目标 */
    }

    /* 新位置需覆盖目标大小，按入参簇大小对齐（对齐单位来自包 30 的调用方） */
    unit = (uint64_t)req->cluster_size;
    rem  = req_bytes % unit;
    aligned = req_bytes;
    if (rem != 0u) {
        pad = unit - rem;
        if (req_bytes > (~(uint64_t)0) - pad) {
            return STFS_BLK_ERR_BADARG;  /* 容量溢出，明确报错 */
        }
        aligned = req_bytes + pad;
    }

    out->action             = STFS_GROW_MIGRATE;
    out->migrated           = 1u;
    out->subject            = req->subject;           /* 迁前主体标识 */
    out->new_subject        = req->migrate_candidate; /* 迁后主体标识 */
    out->new_bytes          = req_bytes;
    out->new_reserved_bytes = aligned;
    return STFS_BLK_OK;
}
