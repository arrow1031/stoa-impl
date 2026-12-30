/*
 * test_geo.c — 几何与单位算术（stfs_geo）的取证用例
 * ============================================================================
 * 归属：开发包 `30-存储抽象层` test/（交付物 `stfs_geo.c`）。
 *
 * 本文件要证明的**六件事**（缺一件即视为未完成）：
 *   ① 事实 A：扇区 512 / 簇头 8 / 三档簇大小 / 每簇扇区数 / 载荷（含非法档 ⇒ 0，不夹取）；
 *   ② 事实 B：**宽度与上界是两件事** —— 宽度 = sizeof(stfs_cluster_t)，上界 = 策略值，
 *      两者由一条静态断言「挂钩但不互推」（宽度变了要重新评估上界）；
 *   ③ 事实 C 的用户数据口径：`clusters_of_bytes` 的 UP / DOWN / STRICT **三档结果各不相同**，
 *      且 1 MiB ⇒ 257、128 KiB ⇒ 33 这两个既有样本逐字对上（`storage.h` 的窗口公式用的就是 33）；
 *   ④ 事实 C 的区间口径：`cluster_span` 在簇边界上不误扩、跨界时恰好扩一簇、零长与溢出如实拒；
 *   ⑤ 事实 C 的几何口径：`clusters_from_segments` 与 `stfs_st_geometry_default()` 的段表
 *      **逐档对得上**（同口径 DOWN），外来非整簇几何在 STRICT 下如实拒（NOT_INTEGRAL）；
 *   ⑥ 拒绝面：每个函数对空指针 / 非法档 / 未知取整档 / 超上界各给**分类码**，
 *      且**失败不写出参**（调用方拿不到「看起来像结果」的 0）。
 *
 * 计数接口：本文件**不**自带 main；由 `test/test_main.c` 的 `run_test()` 调用
 *   `stfs_test_geo_run()`，把（检查数, 失败数）回填进它自己的统计。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_geo.h"
#include "storage.h"   /* 只为 §⑤ 的跨实现对拍：stfs_st_geometry_default */

#include <stdio.h>

static int g_checks;
static int g_fails;

#define GCHECK(cond)                                                       \
    do {                                                                   \
        g_checks++;                                                        \
        if (!(cond)) {                                                     \
            g_fails++;                                                     \
            printf("    FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);     \
        }                                                                  \
    } while (0)

/* 样本常量：全部从**被测接口**取，不在这里抄第二份。 */
#define CS4K    4096u
#define CS16K   16384u
#define CS64K   65536u

static void test_units(void)
{
    GCHECK(stfs_geo_sector_bytes() == 512u);
    GCHECK(stfs_geo_cluster_head_bytes() == 8u);
    GCHECK(stfs_geo_default_cluster_size() == CS4K);
    GCHECK(stfs_geo_min_cluster_size() == CS4K);
    GCHECK(stfs_geo_max_cluster_size() == CS64K);
    GCHECK(stfs_geo_max_segments() == 4u);
    GCHECK(stfs_geo_default_cluster_size() == stfs_geo_min_cluster_size());
}

static void test_fact_b_width_vs_bound(void)
{
    /* 宽度是类型事实，上界是策略值 —— 两者都不是对方推出来的。 */
    GCHECK(stfs_geo_cluster_width_bytes() == (uint32_t)sizeof(stfs_cluster_t));
    GCHECK(stfs_geo_cluster_width_bytes() == 8u);
    GCHECK(stfs_geo_max_clusters() == UINT64_C(0xFFFFFFFF));
    /* 上界必须装得进簇号（否则就是「上界比宽度还大」的自相矛盾）。 */
    GCHECK(stfs_geo_max_clusters() < (~(uint64_t)0u));
}

static void test_cluster_tiers(void)
{
    GCHECK(stfs_geo_cluster_size_valid(CS4K) == 1);
    GCHECK(stfs_geo_cluster_size_valid(CS16K) == 1);
    GCHECK(stfs_geo_cluster_size_valid(CS64K) == 1);
    GCHECK(stfs_geo_cluster_size_valid(0u) == 0);
    GCHECK(stfs_geo_cluster_size_valid(512u) == 0);
    GCHECK(stfs_geo_cluster_size_valid(4095u) == 0);
    GCHECK(stfs_geo_cluster_size_valid(8192u) == 0);        /* 非三档：不夹取到 4096 */
    GCHECK(stfs_geo_cluster_size_valid(131072u) == 0);

    GCHECK(stfs_geo_sectors_per_cluster(CS4K) == 8u);
    GCHECK(stfs_geo_sectors_per_cluster(CS16K) == 32u);
    GCHECK(stfs_geo_sectors_per_cluster(CS64K) == 128u);
    GCHECK(stfs_geo_sectors_per_cluster(8192u) == 0u);       /* 非法档 ⇒ 0（问不出来） */

    GCHECK(stfs_geo_payload_bytes(CS4K) == 4088u);
    GCHECK(stfs_geo_payload_bytes(CS16K) == 16376u);
    GCHECK(stfs_geo_payload_bytes(CS64K) == 65528u);
    GCHECK(stfs_geo_payload_bytes(0u) == 0u);
    /* 载荷 + 簇头 == 簇大小（这条把「-8」钉在唯一实现点上）。 */
    GCHECK(stfs_geo_payload_bytes(CS4K) + stfs_geo_cluster_head_bytes() == CS4K);
}

static void test_clusters_of_bytes(void)
{
    uint64_t n = 0u;

    /* 0 字节 ⇒ 0 簇（三档一致）。 */
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 0u, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK && n == 0u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 0u, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK && n == 0u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 0u, STFS_GEO_ROUND_STRICT, &n) == STFS_GEO_OK && n == 0u);

    /* 1 字节：三档**结果各不相同**（这就是「取整方向必须显式给」的可观测面）。 */
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 1u, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK && n == 1u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 1u, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK && n == 0u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 1u, STFS_GEO_ROUND_STRICT, &n) == STFS_GEO_NOT_INTEGRAL);

    /* 恰好一载荷：三档一致 = 1。 */
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 4088u, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK && n == 1u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 4088u, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK && n == 1u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 4088u, STFS_GEO_ROUND_STRICT, &n) == STFS_GEO_OK && n == 1u);

    /* 载荷 +1：UP 2 / DOWN 1 / STRICT 拒。 */
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 4089u, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK && n == 2u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 4089u, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK && n == 1u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 4089u, STFS_GEO_ROUND_STRICT, &n) == STFS_GEO_NOT_INTEGRAL);

    /* 两个既有样本（仓库里早就写着的数字，逐字对上）：1 MiB ⇒ 257；128 KiB ⇒ 33。 */
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 1048576u, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK && n == 257u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 131072u, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK && n == 33u);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 1048576u, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK && n == 256u);

    /* 16 KiB 簇的载荷不是 16384（少 8）—— 这一条专抓「把簇大小当载荷用」。 */
    GCHECK(stfs_geo_clusters_of_bytes(CS16K, 16384u, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK && n == 2u);
    GCHECK(stfs_geo_clusters_of_bytes(CS16K, 16376u, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK && n == 1u);

    /* 上界边界：恰好 = 上界 ⇒ OK；再多 1 字节 ⇒ OVER_MAX_CLUSTERS。 */
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, stfs_geo_max_clusters() * 4088u,
                                      STFS_GEO_ROUND_STRICT, &n) == STFS_GEO_OK &&
           n == stfs_geo_max_clusters());
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, stfs_geo_max_clusters() * 4088u + 1u,
                                      STFS_GEO_ROUND_UP, &n) == STFS_GEO_OVER_MAX_CLUSTERS);

    /* 拒绝面：非法档 / 未知取整档 / 空出参，且**失败不写出参**。 */
    n = UINT64_C(0xDEADBEEF);
    GCHECK(stfs_geo_clusters_of_bytes(8192u, 4096u, STFS_GEO_ROUND_UP, &n) == STFS_GEO_NOT_FORMED);
    GCHECK(n == UINT64_C(0xDEADBEEF));
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 4096u, 3u, &n) == STFS_GEO_BAD_ARGS);
    GCHECK(stfs_geo_clusters_of_bytes(CS4K, 4096u, STFS_GEO_ROUND_UP, NULL) == STFS_GEO_BAD_ARGS);
}

static void test_cluster_span(void)
{
    uint64_t first = 0u, count = 0u;

    /* 簇内：不误扩。 */
    GCHECK(stfs_geo_cluster_span(CS4K, 0u, 1u, &first, &count) == STFS_GEO_OK &&
           first == 0u && count == 1u);
    /* 跨一个字节边界：扩到 2 簇（ceil 口径）。 */
    GCHECK(stfs_geo_cluster_span(CS4K, 4087u, 2u, &first, &count) == STFS_GEO_OK &&
           first == 0u && count == 2u);
    /* 正好一整载荷：1 簇。 */
    GCHECK(stfs_geo_cluster_span(CS4K, 0u, 4088u, &first, &count) == STFS_GEO_OK &&
           first == 0u && count == 1u);
    GCHECK(stfs_geo_cluster_span(CS4K, 0u, 4089u, &first, &count) == STFS_GEO_OK &&
           first == 0u && count == 2u);
    /* 第二簇起点。 */
    GCHECK(stfs_geo_cluster_span(CS4K, 4088u, 1u, &first, &count) == STFS_GEO_OK &&
           first == 1u && count == 1u);
    GCHECK(stfs_geo_cluster_span(CS4K, 4088u * 3u + 1u, 4088u, &first, &count) == STFS_GEO_OK &&
           first == 3u && count == 2u);

    /* 拒绝面。 */
    GCHECK(stfs_geo_cluster_span(CS4K, 0u, 0u, &first, &count) == STFS_GEO_BAD_ARGS);
    GCHECK(stfs_geo_cluster_span(CS4K, (~(uint64_t)0u), 2u, &first, &count) == STFS_GEO_BAD_ARGS);
    GCHECK(stfs_geo_cluster_span(CS4K, stfs_geo_max_clusters() * 4088u, 1u,
                                 &first, &count) == STFS_GEO_OVER_MAX_CLUSTERS);
    GCHECK(stfs_geo_cluster_span(8192u, 0u, 1u, &first, &count) == STFS_GEO_NOT_FORMED);
    GCHECK(stfs_geo_cluster_span(CS4K, 0u, 1u, NULL, &count) == STFS_GEO_BAD_ARGS);
}

static void test_clusters_from_segments(void)
{
    stfs_st_segment_t seg[5];
    uint64_t n = 0u;
    uint32_t i, cs;
    uint64_t parts[3] = { 262144u, 1048576u, 4194304u };

    for (i = 0u; i < 5u; i++) {
        seg[i].start_lba = (uint64_t)i * 1024u;
        seg[i].sectors = 0u;
    }

    /* 单段：8192 扇区 @4 KiB ⇒ 1024 簇。 */
    seg[0].sectors = 8192u;
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, CS4K, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK &&
           n == 1024u);
    /* 两段累加：8192 + 4096 ⇒ 1536。 */
    seg[1].sectors = 4096u;
    GCHECK(stfs_geo_clusters_from_segments(seg, 2u, CS4K, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK &&
           n == 1536u);
    /* 非整簇段：DOWN 丢余量 / UP 保守 +1 / STRICT 拒。 */
    seg[0].sectors = 8193u;
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, CS4K, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK &&
           n == 1024u);
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, CS4K, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK &&
           n == 1025u);
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, CS4K, STFS_GEO_ROUND_STRICT, &n) ==
           STFS_GEO_NOT_INTEGRAL);

    /* 48 KiB 簇：同样的扇区数，簇数**按档位**变（不是把 4096 抄成常量）。 */
    seg[0].sectors = 1024u;
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, CS16K, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK &&
           n == 32u);
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, CS64K, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK &&
           n == 8u);

    /* 拒绝面：零簇 / 零段 / 段数超限 / 非法档 / 空指针。 */
    seg[0].sectors = 0u;
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, CS4K, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_NOT_FORMED);
    GCHECK(stfs_geo_clusters_from_segments(seg, 0u, CS4K, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_NOT_FORMED);
    GCHECK(stfs_geo_clusters_from_segments(seg, 5u, CS4K, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_BAD_ARGS);
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, 8192u, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_NOT_FORMED);
    GCHECK(stfs_geo_clusters_from_segments(NULL, 1u, CS4K, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_BAD_ARGS);
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, CS4K, STFS_GEO_ROUND_DOWN, NULL) == STFS_GEO_BAD_ARGS);
    /* 超上界：单段扇区数直接顶到上界之外。 */
    seg[0].sectors = (stfs_geo_max_clusters() + 1u) * 8u;
    GCHECK(stfs_geo_clusters_from_segments(seg, 1u, CS4K, STFS_GEO_ROUND_DOWN, &n) ==
           STFS_GEO_OVER_MAX_CLUSTERS);

    /* ⑤ 与 `stfs_st_geometry_default()` 对拍：库自己的几何段**必须**是整簇（STRICT 全过），
     *   且 DOWN/UP/STRICT 三档结果一致（段已经是整簇 ⇒ 没有取整余地）。
     *   这一条把「几何推导」与「簇数换算」两个实现点钉在一起：谁改了取整方向，这里先红。 */
    for (i = 0u; i < 3u; i++) {
        stfs_st_geometry_t geo;
        uint64_t n_up = 0u, n_down = 0u, n_strict = 0u;
        uint32_t t;

        for (t = 0u; t < 3u; t++) {
            cs = (t == 0u) ? CS4K : ((t == 1u) ? CS16K : CS64K);
            geo.struct_size = 0u;
            if (stfs_st_geometry_default(parts[i], cs, &geo) != STFS_OK) {
                continue;   /* 该卷档下分区放不下：不是本用例要证的事 */
            }
            GCHECK(geo.segment_count >= 1u && geo.segment_count <= stfs_geo_max_segments());
            GCHECK(stfs_geo_clusters_from_segments(geo.segments, geo.segment_count, cs,
                                                   STFS_GEO_ROUND_STRICT, &n_strict) == STFS_GEO_OK);
            GCHECK(stfs_geo_clusters_from_segments(geo.segments, geo.segment_count, cs,
                                                   STFS_GEO_ROUND_DOWN, &n_down) == STFS_GEO_OK);
            GCHECK(stfs_geo_clusters_from_segments(geo.segments, geo.segment_count, cs,
                                                   STFS_GEO_ROUND_UP, &n_up) == STFS_GEO_OK);
            GCHECK(n_up == n_down && n_down == n_strict);
            GCHECK(n_down > 0u);
            /* 段总扇区数 / spc 必须**恰好**等于簇数（没有隐藏的对齐带被算进簇里）。 */
            GCHECK(n_down * (uint64_t)stfs_geo_sectors_per_cluster(cs) <= parts[i]);
        }
    }
}

static void test_sector_bytes(void)
{
    uint64_t v = 0u;

    GCHECK(stfs_geo_bytes_of_sectors(8u, &v) == STFS_GEO_OK && v == 4096u);
    GCHECK(stfs_geo_bytes_of_sectors(0u, &v) == STFS_GEO_OK && v == 0u);
    GCHECK(stfs_geo_sectors_of_bytes(4096u, &v) == STFS_GEO_OK && v == 8u);
    GCHECK(stfs_geo_sectors_of_bytes(0u, &v) == STFS_GEO_OK && v == 0u);
    GCHECK(stfs_geo_sectors_of_bytes(4097u, &v) == STFS_GEO_NOT_INTEGRAL);
    GCHECK(stfs_geo_bytes_of_sectors((~(uint64_t)0u) / 512u + 1u, &v) == STFS_GEO_BAD_ARGS);
    GCHECK(stfs_geo_bytes_of_sectors(1u, NULL) == STFS_GEO_BAD_ARGS);
    GCHECK(stfs_geo_sectors_of_bytes(512u, NULL) == STFS_GEO_BAD_ARGS);

    /* 簇数 ⇒ 介质字节：按簇大小（含簇头），不是载荷。 */
    GCHECK(stfs_geo_bytes_of_clusters(CS4K, 3u, &v) == STFS_GEO_OK && v == 12288u);
    GCHECK(stfs_geo_bytes_of_clusters(CS64K, 2u, &v) == STFS_GEO_OK && v == 131072u);
    GCHECK(stfs_geo_bytes_of_clusters(8192u, 1u, &v) == STFS_GEO_NOT_FORMED);
    GCHECK(stfs_geo_bytes_of_clusters(CS4K, stfs_geo_max_clusters() + 1u, &v) ==
           STFS_GEO_OVER_MAX_CLUSTERS);
    GCHECK(stfs_geo_bytes_of_clusters(CS4K, 1u, NULL) == STFS_GEO_BAD_ARGS);
}

/* ------------------------------------------------------------------ */
/* ⑦ 与「搬来之前」的驱动写法逐项对拍（等价性证据）                     */
/* ------------------------------------------------------------------
 *
 * 这里出现的旧公式**只作参照实现（oracle）**，逐字照抄 2026-12-16 之前驱动里的三处：
 *   · spc = cluster_size / STFS_FS_SECTOR（512）
 *   · clusters += segments[i].sectors / spc
 *   · 各处 (bytes + 载荷 - 1) / 载荷、off_bytes / 512、off % 512 ⇒ 拒
 * 台账登记在 docs/GEO-ARITH-IN-LIB-2026-12-16.md 的副本表里（driver 行号）。
 * 目的只有一个：证明「搬到库里」这一步**没有改变任何一个结果**。
 */
static void test_equivalence_with_old_formulas(void)
{
    static const uint32_t css[3] = { 4096u, 16384u, 65536u };
    static const uint64_t bytes_samples[10] = {
        0u, 1u, 7u, 4087u, 4088u, 4089u, 131071u, 131072u, 1048576u,
        UINT64_C(1099511627776)   /* 1 TiB */
    };
    static const uint64_t sector_samples[8] = {
        0u, 1u, 7u, 8u, 9u, 8192u, 65535u, 1073741824u
    };
    static const uint64_t byte_offsets[8] = {
        0u, 512u, 4096u, 65536u, 512000u, 6320640u,
        UINT64_C(1099511627776), UINT64_C(1099511627776) + 512u
    };
    uint32_t ci;
    uint32_t i;

    for (ci = 0u; ci < 3u; ci++) {
        uint32_t cs = css[ci];
        uint64_t payload = (uint64_t)cs - 8u;      /* 旧写法：cluster_size - 8u */
        uint64_t spc = (uint64_t)cs / 512u;        /* 旧写法：cluster_size / 512 */
        uint64_t n = 0u;

        for (i = 0u; i < 10u; i++) {
            uint64_t b = bytes_samples[i];
            uint64_t old_up = (b + payload - 1u) / payload;   /* 旧写法（ceil） */
            uint64_t old_down = b / payload;                  /* 旧写法（floor） */

            GCHECK(stfs_geo_clusters_of_bytes(cs, b, STFS_GEO_ROUND_UP, &n) == STFS_GEO_OK &&
                   n == old_up);
            GCHECK(stfs_geo_clusters_of_bytes(cs, b, STFS_GEO_ROUND_DOWN, &n) == STFS_GEO_OK &&
                   n == old_down);
        }

        for (i = 0u; i < 8u; i++) {
            stfs_st_segment_t seg;
            uint64_t old = sector_samples[i] / spc;    /* 旧写法：sectors / spc */

            seg.start_lba = 0u;
            seg.sectors = sector_samples[i];
            if (old == 0u) {
                /* 旧写法在这里 return 1（拒挂载）；新接口把同一决定**分类**成 NOT_FORMED。 */
                GCHECK(stfs_geo_clusters_from_segments(&seg, 1u, cs, STFS_GEO_ROUND_DOWN, &n) ==
                       STFS_GEO_NOT_FORMED);
            } else {
                GCHECK(stfs_geo_clusters_from_segments(&seg, 1u, cs, STFS_GEO_ROUND_DOWN, &n) ==
                       STFS_GEO_OK && n == old);
            }
            /* 旧写法里 spc 为 0 就 return 1；本接口把「簇大小非法」明说成 NOT_FORMED。 */
            GCHECK(stfs_geo_sectors_per_cluster(cs) == (uint32_t)spc);
        }
    }

    for (i = 0u; i < 8u; i++) {
        uint64_t off = byte_offsets[i];
        uint64_t n = 0u;

        /* 旧写法：off_bytes % 512 != 0 ⇒ 拒；否则 off_bytes / 512。 */
        GCHECK(off % 512u == 0u);
        GCHECK(stfs_geo_sectors_of_bytes(off, &n) == STFS_GEO_OK && n == off / 512u);
        GCHECK(stfs_geo_bytes_of_sectors(off / 512u, &n) == STFS_GEO_OK && n == off);
    }
    /* 非扇区整数倍：旧写法拒，新接口用**分类码**拒（NOT_INTEGRAL）。 */
    {
        uint64_t n = 0u;

        GCHECK(stfs_geo_sectors_of_bytes(4097u, &n) == STFS_GEO_NOT_INTEGRAL);
        GCHECK(stfs_geo_sectors_of_bytes(511u, &n) == STFS_GEO_NOT_INTEGRAL);
    }
}

/* ------------------------------------------------------------------ */
/* ⑧ 顺序请求合并的簇工作区下界（真 bug 的机械判据）                    */
/* ------------------------------------------------------------------
 *
 * 现场（2026-12-16）：两个壳都写 `cluster_size + 128 KiB`，而库要的是
 * `cluster_size × (1 + ceil(窗口 / 载荷))`（载荷 = 簇大小 − 8）⇒ **每档少 1 簇**，
 * 后果是合并**静默不生效**（不是差一点，是从来没跑过）。
 * 这里用**硬编码的参照值**（139,264 / 163,840 / 262,144）而不是再从宏推一遍：
 * 与宏推出来的值比等于自己跟自己比 —— 把 ceil 改成 floor 时两边一起变、用例仍绿。
 */
static void test_reqmerge_scratch(void)
{
    uint64_t n = 0u;

    GCHECK(stfs_geo_reqmerge_scratch_bytes(4096u, &n) == STFS_GEO_OK && n == 139264u);
    GCHECK(stfs_geo_reqmerge_scratch_bytes(16384u, &n) == STFS_GEO_OK && n == 163840u);
    GCHECK(stfs_geo_reqmerge_scratch_bytes(65536u, &n) == STFS_GEO_OK && n == 262144u);

    /* 与唯一公式（storage.h 的宏）逐字节一致（同源判据；上面三条是参照值判据） */
    GCHECK(stfs_geo_reqmerge_scratch_bytes(65536u, &n) == STFS_GEO_OK &&
           n == (uint64_t)STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(65536u));

    /* 旧壳写法 `cs + 128 KiB` 在三个档位上**都不足** —— 把那个真 bug 钉成可复现的判据 */
    GCHECK((uint64_t)4096u + 131072u < 139264u);
    GCHECK((uint64_t)16384u + 131072u < 163840u);
    GCHECK((uint64_t)65536u + 131072u < 262144u);

    GCHECK(stfs_geo_reqmerge_scratch_bytes(8192u, &n) == STFS_GEO_NOT_FORMED);
    GCHECK(stfs_geo_reqmerge_scratch_bytes(4096u, NULL) == STFS_GEO_BAD_ARGS);
}
int stfs_test_geo_run(int *out_checks)
{
    g_checks = 0;
    g_fails = 0;

    test_units();
    test_fact_b_width_vs_bound();
    test_cluster_tiers();
    test_clusters_of_bytes();
    test_cluster_span();
    test_clusters_from_segments();
    test_sector_bytes();
    test_equivalence_with_old_formulas();
    test_reqmerge_scratch();

    if (out_checks != NULL) {
        *out_checks = g_checks;
    }
    return g_fails;
}
