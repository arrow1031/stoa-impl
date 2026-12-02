/*
 * d0_geometry.c — 对齐判定与块大小记录的实现
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。契约与边界见同目录 `d0_geometry.h` 顶部注释。
 *
 * 两条最容易被写错的纪律，在这里落地：
 *   ① **不假设 512**：本文件（以及本包任何文件）都不出现"按 512 硬推"的路径；
 *      需要 FS 扇区字节数时只引用 `STFS_ST_SECTOR_BYTES`（`AC-D0.19`）。
 *   ② **无全局状态**：块大小只在 `d0_geometry_t` 里；同一次运行交错处理两种
 *      块大小的设备必须互不污染（`AC-D0.18`）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_geometry.h"
#include "stfs_storage_layout.h"   /* STFS_ST_SECTOR_BYTES：FS 扇区字节数的唯一事实源（包 30） */

#if defined(D0_TEST_MUTATE_BLOCKSIZE_STATIC)
/*
 * 仅**测试构建**（`build.py --mutate-blocksize-static`）用：把块大小落进
 * **文件级静态变量**并只记第一次见到的值，用来证明 `AC-D0.18` 的"交错调用
 * 互不污染"用例**有牙**（该模式下 `AC-D0.18` 必须报红）。
 * 正常构建不含这一段。
 */
static uint32_t d0_geo_first_block;
#endif

/* 2 的幂判定（块大小/簇大小的合法性，`AC-D0.17`）。 */
static int d0_is_pow2_u32(uint32_t v)
{
    return (v != 0u) && ((v & (v - 1u)) == 0u);
}

stfs_status_t d0_geometry_init(d0_geometry_t *g, uint32_t block_size,
                               uint32_t cluster_size, uint64_t total_lbas)
{
    if (g == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 设备自述的块大小：0 与非 2 的幂都不接受（不得回落成"默认 512"）。 */
    if (!d0_is_pow2_u32(block_size)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (!d0_is_pow2_u32(cluster_size)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (total_lbas == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    g->block_size = block_size;
    g->cluster_size = cluster_size;
    g->total_lbas = total_lbas;
    return STFS_OK;
}

stfs_status_t d0_geometry_lba_to_bytes(uint64_t lba, uint64_t *out_bytes)
{
    if (out_bytes == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (lba > (UINT64_MAX / (uint64_t)STFS_ST_SECTOR_BYTES)) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_bytes = lba * (uint64_t)STFS_ST_SECTOR_BYTES;
    return STFS_OK;
}

stfs_status_t d0_geometry_check_start(const d0_geometry_t *g, uint64_t start_lba)
{
    uint64_t bytes = 0u;
    uint32_t block;
    stfs_status_t rc;

    if (g == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = d0_geometry_lba_to_bytes(start_lba, &bytes);
    if (rc != STFS_OK) {
        return rc;
    }
#if defined(D0_TEST_MUTATE_BLOCKSIZE_STATIC)
    if (d0_geo_first_block == 0u) {
        d0_geo_first_block = g->block_size;
    }
    block = d0_geo_first_block;   /* 变异：块大小取自静态存储 ⇒ 交错调用互相污染 */
#else
    block = g->block_size;
#endif
    /* ① 设备块大小对齐（按**实测**块大小，不是 512） */
    if ((bytes % (uint64_t)block) != 0u) {
        return STFS_ERR_ALIGN_INVALID;
    }
    /* ② 簇大小对齐 */
    if ((bytes % (uint64_t)g->cluster_size) != 0u) {
        return STFS_ERR_ALIGN_INVALID;
    }
    return STFS_OK;
}

stfs_status_t d0_geometry_check_end(const d0_usable_t *usable, uint64_t last_lba)
{
    if (usable == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (last_lba < usable->first_usable_lba) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 上限已经包含了"≤ 盘的总 LBA 数 - 1"与 GPT 的"≤ LastUsableLBA /
     * 不覆盖备份表区"两个事实（见 d0_geometry_gpt_layout / _mbr）。 */
    if (last_lba > usable->last_usable_lba) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

stfs_status_t d0_geometry_check_extent(const d0_geometry_t *g, const d0_usable_t *usable,
                                       uint64_t start_lba, uint64_t count)
{
    stfs_status_t rc;

    if (count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = d0_geometry_check_start(g, start_lba);
    if (rc != STFS_OK) {
        return rc;
    }
    if (start_lba > (UINT64_MAX - count)) {   /* 回绕防护 */
        return STFS_ERR_INVALID_ARG;
    }
    return d0_geometry_check_end(usable, start_lba + count - 1u);
}

stfs_status_t d0_geometry_usable_mbr(uint64_t total_lbas, d0_usable_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (total_lbas < 2u) {          /* 至少要放得下 MBR 本身 */
        return STFS_ERR_NO_SPACE;
    }
    out->first_usable_lba = 1u;
    out->last_usable_lba = total_lbas - 1u;
    return STFS_OK;
}

stfs_status_t d0_geometry_gpt_layout_bs(uint64_t total_lbas, uint32_t entry_count,
                                        uint32_t block_bytes, d0_gpt_layout_t *out)
{
    uint64_t array_bytes, array_blocks;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 块大小判据与 d0_geometry_init 同源（AC-D0.17）：2 的幂、且不小于 FS 扇区。
     * 0 ⇒ FS 扇区（既有调用方零改动，512 路径逐字节不变）。 */
    if (block_bytes == 0u) {
        block_bytes = STFS_ST_SECTOR_BYTES;
    }
    if (block_bytes < STFS_ST_SECTOR_BYTES ||
        (block_bytes & (block_bytes - 1u)) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (entry_count == 0u) {
        entry_count = D0_GPT_ENTRY_MIN;
    }
    array_bytes = (uint64_t)entry_count * (uint64_t)D0_GPT_ENTRY_BYTES;
    /* 条目数组必须是**整数个设备逻辑块**（UEFI 规范：数组长度是块大小的整数倍）。
     * 不是整数倍 ⇒ 明确拒；**绝不向上取整**（取整后 first_usable / 备份条目位置
     * 会与盘上实写的字节位置不一致——最坏的失败形态）。 */
    if ((array_bytes % (uint64_t)block_bytes) != 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    array_blocks = array_bytes / (uint64_t)block_bytes;
    /* 盘上至少要放得下：LBA0 + 主表头 + 主条目数组 + 备份条目数组 + 备份表头 */
    if (total_lbas < (2u * array_blocks + 4u)) {
        return STFS_ERR_NO_SPACE;
    }
    out->primary_header_lba = 1u;
    out->primary_entry_lba = 2u;
    out->backup_header_lba = total_lbas - 1u;
    out->backup_entry_lba = total_lbas - 1u - array_blocks;
    out->usable.first_usable_lba = 2u + array_blocks;
    out->usable.last_usable_lba = out->backup_entry_lba - 1u;
    return STFS_OK;
}

stfs_status_t d0_geometry_gpt_layout(uint64_t total_lbas, uint32_t entry_count,
                                     d0_gpt_layout_t *out)
{
    /* FS 扇区单位 = 512 B 块：与历史实现逐字节同值（本函数曾是唯一实现点）。 */
    return d0_geometry_gpt_layout_bs(total_lbas, entry_count, STFS_ST_SECTOR_BYTES, out);
}
