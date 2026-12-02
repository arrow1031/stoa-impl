/*
 * test/test_align.c — `AC-D0.14`（起始对齐）/ `AC-D0.15`（尾部不越界）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。入口 `d0_run_align()` 由 `test_guid.c` 的 main 调用。
 *
 * 关键纪律：不满足对齐/越界时**明确报错，不自动向上取整**
 * （自动取整会让包 20 按错误的偏移去打开，而全链路一处都不报错）。
 *
 * 本文件里的 `512` 是**测试侧独立复算**用的 FS 扇区字节数（冻结格式常量
 * `STFS_ST_SECTOR_BYTES` 的值）：实现侧不得写字面量（`AC-D0.19` 由 build.py 扫描），
 * 测试侧复算属 `10-公共约定` §14.4 表内永久允许。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_geometry.h"
#include <stdio.h>

static int g_fail;
static int g_checks;

static void d0_expect(int cond, const char *what)
{
    g_checks++;
    if (cond == 0) {
        g_fail++;
        printf("    FAIL %s\n", what);
    }
}

static uint64_t gcd64(uint64_t a, uint64_t b)
{
    while (b != 0u) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* 块大小与簇大小的最小公倍数（字节）：能同时满足两条对齐的最小起点字节数。 */
static uint64_t lcm_bytes(uint32_t block, uint32_t cluster)
{
    uint64_t g = gcd64((uint64_t)block, (uint64_t)cluster);
    return ((uint64_t)block / g) * (uint64_t)cluster;
}

/* ---------------------------------------------------------------- AC-D0.14 */

static void align_case_combos(void)
{
    static const uint32_t blocks[3] = {512u, 2048u, 4096u};
    static const uint32_t clusters[3] = {4096u, 16384u, 65536u};
    uint32_t bi, ci, combos = 0u;
    int f0 = g_fail;

    for (bi = 0u; bi < 3u; ++bi) {
        for (ci = 0u; ci < 3u; ++ci) {
            d0_geometry_t g;
            uint64_t start_lba;
            uint64_t bytes = lcm_bytes(blocks[bi], clusters[ci]);

            d0_expect(d0_geometry_init(&g, blocks[bi], clusters[ci], 262144u) == STFS_OK,
                      "几何初始化（块大小按实测）");
            /* 块大小**只记录**，不做任何换算 */
            d0_expect(g.block_size == blocks[bi] && g.cluster_size == clusters[ci],
                      "块大小/簇大小被原样记录");
            start_lba = bytes / 512u;
            d0_expect(d0_geometry_check_start(&g, start_lba) == STFS_OK,
                      "同时满足块大小与簇大小对齐的起点必须通过");
            d0_expect(d0_geometry_check_start(&g, start_lba * 3u) == STFS_OK,
                      "对齐点的整数倍也必须通过");
            /* 单看字节换算也要一致（唯一实现点是 STFS_ST_SECTOR_BYTES） */
            {
                uint64_t out_bytes = 0u;
                d0_expect(d0_geometry_lba_to_bytes(start_lba, &out_bytes) == STFS_OK &&
                          out_bytes == bytes, "LBA → 字节换算正确");
            }
            combos += 1u;
        }
    }
    printf("[D0-AC-D0.14] %s combos=%u\n", (g_fail == f0) ? "PASS" : "FAIL", (unsigned)combos);
}

static void align_case_combos_neg(void)
{
    static const uint32_t blocks[3] = {512u, 2048u, 4096u};
    static const uint32_t clusters[3] = {4096u, 16384u, 65536u};
    uint32_t bi, ci, combos = 0u;
    int f0 = g_fail;

    for (bi = 0u; bi < 3u; ++bi) {
        for (ci = 0u; ci < 3u; ++ci) {
            d0_geometry_t g;
            uint64_t start_lba;
            uint64_t bytes = lcm_bytes(blocks[bi], clusters[ci]);

            d0_expect(d0_geometry_init(&g, blocks[bi], clusters[ci], 262144u) == STFS_OK,
                      "几何初始化");
            start_lba = (bytes / 512u) - 1u;      /* 差 1 个 FS 扇区 */
            /* 两条对齐条件返回**同一个**明确错误码（本包不新增错误码） */
            d0_expect(d0_geometry_check_start(&g, start_lba) == STFS_ERR_ALIGN_INVALID,
                      "差 1 扇区必须报 STFS_ERR_ALIGN_INVALID（不得自动向上取整）");
            combos += 1u;
        }
    }
    printf("[D0-AC-D0.14-NEG] %s combos=%u\n", (g_fail == f0) ? "PASS" : "FAIL", (unsigned)combos);
}

/* ---------------------------------------------------------------- AC-D0.15 */

static void align_case_end(void)
{
    d0_usable_t u;
    d0_gpt_layout_t lay;
    int f0 = g_fail;

    /* MBR：末尾必须 ≤ 盘的总 LBA 数 - 1 */
    d0_expect(d0_geometry_usable_mbr(262144u, &u) == STFS_OK, "MBR 可用区间推导");
    d0_expect(u.first_usable_lba == 1u, "MBR 可用区从 LBA 1 起（LBA0 是分区表本身）");
    d0_expect(u.last_usable_lba == 262143u, "MBR 上限 = 总 LBA - 1");
    d0_expect(d0_geometry_check_end(&u, 262143u) == STFS_OK, "恰好等于上限必须成功");
    d0_expect(d0_geometry_check_end(&u, 262144u) != STFS_OK, "恰好超出 1 扇区必须报错");
    d0_expect(d0_geometry_check_end(&u, 0u) != STFS_OK, "低于可用起点必须报错");

    /* GPT：上限还须 ≤ LastUsableLBA，且不得覆盖盘尾的备份表区 */
    d0_expect(d0_geometry_gpt_layout(262144u, 0u, &lay) == STFS_OK, "GPT 摆位推导");
    d0_expect(lay.usable.first_usable_lba == 34u &&
              lay.usable.last_usable_lba == 262110u,
              "GPT 可用区间 = 主表之后 … 备份表之前（34 / 末-34）");
    d0_expect(d0_geometry_check_end(&lay.usable, lay.usable.last_usable_lba) == STFS_OK,
              "恰好等于 GPT 上限必须成功");
    d0_expect(d0_geometry_check_end(&lay.usable, lay.usable.last_usable_lba + 1u) != STFS_OK,
              "超出 GPT 上限 1 扇区必须报错");
    d0_expect(d0_geometry_check_end(&lay.usable, 262143u) != STFS_OK,
              "覆盖备份表区必须报错（哪怕还没到盘末）");
    printf("[D0-AC-D0.15] %s\n", (g_fail == f0) ? "PASS" : "FAIL");

    /* 负对照：恰好上限（成功）与超出 1 扇区（报错）**两条都跑** */
    f0 = g_fail;
    d0_expect(d0_geometry_check_end(&u, u.last_usable_lba) == STFS_OK &&
              d0_geometry_check_end(&u, u.last_usable_lba + 1u) == STFS_ERR_INVALID_ARG,
              "恰好上限成功 + 超 1 扇区报错，两条都必须成立");
    printf("[D0-AC-D0.15-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

int d0_run_align(void)
{
    align_case_combos();
    align_case_combos_neg();
    align_case_end();
    printf("    （对齐检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}
