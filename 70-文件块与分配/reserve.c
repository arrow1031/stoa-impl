/*
 * reserve.c — 包 70（文件块与分配）· 批 70-A
 * 预留分档与预留查询。
 *
 * 口径：
 *   - 小文件（size <= STFS_SMALL_FILE_LIMIT_BYTES）预留为**绝对字节数**
 *     （= STFS_SMALL_FILE_RESERVE_BYTES，≥ 64 KiB），**不随文件大小成比例放大**：
 *     1 字节与 32 KiB 的小文件命中同一预留，正是"不按比例"的可观测证据。
 *   - 大文件预留至少覆盖文件本身，按调用方给出的簇大小对齐
 *     （簇几何归包 30；本包只用入参 cluster_size，不定义任何几何常量）。
 *
 * 纪律：无动态分配、无运行期断言、不含宿主头。
 */

#include "stfs_block_alloc.h"

stfs_blk_status_t stfs_reserve_query(uint32_t cluster_size,
                                     uint64_t file_size,
                                     stfs_reserve_info_t *out)
{
    uint64_t unit;
    uint64_t umax;
    uint64_t rem;
    uint64_t pad;
    uint64_t aligned;

    if (out == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (cluster_size == 0u) {
        return STFS_BLK_ERR_BADARG;
    }

    /* 小文件：预留取绝对值下限，与文件大小无关 → 不按比例。 */
    if (file_size <= (uint64_t)STFS_SMALL_FILE_LIMIT_BYTES) {
        out->tier = STFS_RESERVE_TIER_SMALL;
        out->reserve_bytes = (uint64_t)STFS_SMALL_FILE_RESERVE_BYTES;
        return STFS_BLK_OK;
    }

    /* 大文件：至少容纳文件本身，按入参簇大小对齐（对齐单位来自包 30 的调用方）。 */
    unit = (uint64_t)cluster_size;
    rem = file_size % unit;
    aligned = file_size;
    if (rem != 0u) {
        pad = unit - rem;
        umax = ~(uint64_t)0;
        if (file_size > (umax - pad)) {
            return STFS_BLK_ERR_BADARG;  /* 容量溢出，明确报错而非截断 */
        }
        aligned = file_size + pad;
    }

    out->tier = STFS_RESERVE_TIER_LARGE;
    out->reserve_bytes = aligned;
    return STFS_BLK_OK;
}
