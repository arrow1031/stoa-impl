/*
 * test/test_blocksize.c — `AC-D0.17`（块大小按实测、0/非 2 的幂报错）
 *                          / `AC-D0.18`（512 与 2048 同机共存、交错调用互不污染）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。入口 `d0_run_blocksize()` 由 `test_guid.c` 的 main 调用。
 *
 * 真机锚点（`10-公共约定` §16.1，`verify/vm_smoke.py` 串口实录）：
 *   OVMF 的 VVFAT 设备报 `block_size=2048`、StFS 裸盘镜像报 `block_size=512`——**同机共存**。
 * 因此本包**没有任何默认块大小**，也不允许把它放进全局/静态变量。
 *
 * `AC-D0.18-NEG`（"若把块大小存进静态变量，交错调用必红"）由 `build.py`
 * 的 `--mutate-blocksize-static` 定向变异证明：那会把 `d0_geometry.c` 的块大小
 * 改成"只记第一次见到的值"，于是交错用例必须报红。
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

/* ---------------------------------------------------------------- AC-D0.17 */

static void bs_case_init(void)
{
    d0_geometry_t g;
    uint32_t seen512 = 0u;
    int f0 = g_fail;

    d0_expect(d0_geometry_init(&g, 0u, 4096u, 262144u) == STFS_ERR_INVALID_ARG,
              "块大小 0 必须报错（**不得**回落成默认 512）");
    d0_expect(d0_geometry_init(&g, 3u, 4096u, 262144u) == STFS_ERR_INVALID_ARG,
              "块大小非 2 的幂必须报错");
    d0_expect(d0_geometry_init(&g, 1000u, 4096u, 262144u) == STFS_ERR_INVALID_ARG,
              "块大小 1000（非 2 的幂）必须报错");
    d0_expect(d0_geometry_init(&g, 2048u, 0u, 262144u) == STFS_ERR_INVALID_ARG,
              "簇大小 0 必须报错");
    d0_expect(d0_geometry_init(&g, 2048u, 4096u, 0u) == STFS_ERR_INVALID_ARG,
              "总扇区数 0 必须报错");
    d0_expect(d0_geometry_init(&g, 512u, 4096u, 262144u) == STFS_OK, "块大小 512 合法");
    d0_expect(g.block_size == 512u, "块大小被**记录**（原样，不做换算）");
    seen512 = g.block_size;
    d0_expect(d0_geometry_init(&g, 2048u, 4096u, 262144u) == STFS_OK, "块大小 2048 合法");
    d0_expect(g.block_size == 2048u, "块大小被原样更新");
    d0_expect(d0_geometry_init(&g, 4096u, 65536u, 262144u) == STFS_OK, "块大小 4096 合法");
    d0_expect(g.block_size == 4096u, "块大小 4096 被原样记录");
    printf("[D0-AC-D0.17] %s blocksize=%u\n", (g_fail == f0) ? "PASS" : "FAIL",
           (unsigned)seen512);

    /* 负对照：0 与非 2 的幂各一例，两条都必须报错 */
    f0 = g_fail;
    d0_expect(d0_geometry_init(&g, 0u, 4096u, 262144u) == STFS_ERR_INVALID_ARG &&
              d0_geometry_init(&g, 3u, 4096u, 262144u) == STFS_ERR_INVALID_ARG,
              "0 与非 2 的幂两条都必须报错");
    printf("[D0-AC-D0.17-NEG] %s cases=2\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* ---------------------------------------------------------------- AC-D0.18 */

static void bs_case_coexist(void)
{
    d0_geometry_t raw;      /* StFS 裸盘镜像：块 512 */
    d0_geometry_t vvfat;    /* OVMF VVFAT：块 2048 */
    uint32_t round;
    int f0 = g_fail;

    /*
     * 簇大小取 512（等于裸盘的块大小），使"块大小被静态变量污染"必然改变判定结果：
     * 正确实现下 2048 设备上的 LBA1（512 B）**不对齐**；若块大小被污染成 512，
     * 这条判定就会错误地通过 ⇒ 用例变红（AC-D0.18-NEG 的变异就是钉这一点）。
     */
    d0_expect(d0_geometry_init(&raw, 512u, 512u, 262144u) == STFS_OK, "裸盘：块 512 / 簇 512");
    d0_expect(d0_geometry_init(&vvfat, 2048u, 512u, 262144u) == STFS_OK,
              "VVFAT：块 2048 / 簇 512");

    for (round = 0u; round < 8u; ++round) {
        if ((round & 1u) == 0u) {
            d0_expect(d0_geometry_check_start(&raw, 1u) == STFS_OK,
                      "交错：512 设备 LBA1（512 B）对齐");
            d0_expect(d0_geometry_check_start(&vvfat, 1u) == STFS_ERR_ALIGN_INVALID,
                      "交错：2048 设备 LBA1（512 B）**不**对齐");
        } else {
            d0_expect(d0_geometry_check_start(&vvfat, 1u) == STFS_ERR_ALIGN_INVALID,
                      "交错（反序）：2048 设备 LBA1 不对齐");
            d0_expect(d0_geometry_check_start(&raw, 1u) == STFS_OK,
                      "交错（反序）：512 设备 LBA1 对齐");
        }
        d0_expect(raw.block_size == 512u && vvfat.block_size == 2048u,
                  "两个描述对象各自保留设备自述的块大小（互不污染）");
        d0_expect(d0_geometry_check_start(&vvfat, 4u) == STFS_OK,
                  "2048 设备 LBA4（2048 B）对齐");
        d0_expect(d0_geometry_check_start(&raw, 4u) == STFS_OK,
                  "512 设备 LBA4 对齐");
    }
    printf("[D0-AC-D0.18] %s vvfat=2048 raw=512\n", (g_fail == f0) ? "PASS" : "FAIL");
}

int d0_run_blocksize(void)
{
    bs_case_init();
    bs_case_coexist();
    printf("    （块大小检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}
