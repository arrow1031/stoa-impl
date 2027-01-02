/*
 * test/test_layout.c —— 动作 90（程序文件夹优化）批 90-C 证据用例：放置策略
 * ============================================================================
 * 覆盖（均**窗口外单独登记**，门禁窗口仍是 [9,11]）：
 *   AC-90.6  程序文件区**紧凑排列**（无预留浪费）
 *   AC-90.7  写区按普通块规则（**有预留与间隔**）
 *   AC-90.8  > 64 MB 大文件**独立成块**且**物理连续**
 *   AC-90.12 可引导卷上内核文件进**长期稳定的连续区域**（LBA 稳定性断言）
 *
 * 组织：本文件**不带 main**（框架硬约定：全包只能有一个 main），导出具名入口
 * `stfs_run_layout_tests()`，由 `test/test_detect.c` 的 main 调用。
 *
 * `AC-90.12` 是**跨包**证据：放置由本包做，"稳定"由包 `70` 的整理闸门
 * （`INV-6` 的唯一执行点）判定 —— 本文件**只调用** `stfs_defrag_block()`，不重写那条判据。
 */

#include <stdio.h>

#include "stfs_proglayout.h"

static int l_checks = 0;
static int l_fails = 0;

#define L_EXPECT(cond)                                                          \
    do {                                                                        \
        l_checks++;                                                             \
        if (!(cond)) {                                                          \
            l_fails++;                                                          \
            printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
        }                                                                       \
    } while (0)

#define L_MARK(ac, fails_before, detail)                                        \
    printf("[90-%s] %s %s\n", ac, ((l_fails == (fails_before)) ? "PASS" : "FAIL"), (detail))

static void fill_free(stfs_cluster_state_t *st, uint64_t n)
{
    uint64_t i;
    for (i = 0u; i < n; ++i) {
        st[i] = STFS_CLUSTER_FREE;
    }
}

/* ================================================================== */
/* AC-90.6  程序文件区紧凑排列（无预留浪费）                           */
/* ================================================================== */

static void t_ac90_6_program_tight(void)
{
    stfs_prog_place_request_t req;
    stfs_prog_place_plan_t    plan;
    stfs_prog_region_pick_t   pick;
    stfs_prog_region_pick_t   waste;
    static stfs_cluster_state_t st[16];
    int before = l_fails;

    req.struct_size = (uint32_t)sizeof(req);
    req.reserved0 = 0u;
    req.file_bytes = 3u * 4096u;      /* 3 个簇 */
    req.is_kernel_file = 0u;
    req.is_program_file = 1u;
    req.reserved1[0] = req.reserved1[1] = req.reserved1[2] = 0u;
    req.reserved1[3] = req.reserved1[4] = req.reserved1[5] = 0u;

    L_EXPECT(stfs_prog_place_plan(&req, 4096u, &plan) == STFS_OK);
    L_EXPECT(plan.region == (uint32_t)STFS_PROG_REGION_PROGRAM);
    L_EXPECT(plan.no_reserve == 1u);            /* ← AC-90.6 的核心：程序文件区无预留 */
    L_EXPECT(plan.long_term_stable == 0u);
    L_EXPECT(plan.contiguous == 0u);
    L_EXPECT(plan.required_clusters == 3u);

    /* 表：前两簇已用、第 11 簇延迟释放、其余空闲。 */
    fill_free(st, 16u);
    st[0] = STFS_CLUSTER_USED;
    st[1] = STFS_CLUSTER_USED;
    st[10] = STFS_CLUSTER_DELAYED;

    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 3u, 0u, 1u, &pick) == STFS_OK);
    L_EXPECT(pick.start_cluster == 2u);         /* 最早的那一段：前面一个簇都没浪费 */
    L_EXPECT(pick.clusters == 3u);
    L_EXPECT(pick.reserved_clusters == 0u);     /* ← 无预留浪费 */
    L_EXPECT(pick.contiguous == 1u);
    L_EXPECT(pick.scanned == 5u);               /* 扫了 0..4 就定下来了 */
    L_EXPECT(st[2] == STFS_CLUSTER_FREE && st[3] == STFS_CLUSTER_FREE &&
             st[4] == STFS_CLUSTER_FREE);
    L_EXPECT((pick.start_cluster + pick.clusters - 1u) == 4u);   /* 一个洞都没有 */

    /* 差分对照：把**写区规则**用到程序文件上（留 2 个预留）⇒ 多占 2 个簇 = 浪费。
     * 这条断言就是"紧凑 vs 浪费"的牙：两种做法在这里给出不同的 `reserved_clusters`。 */
    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 3u, 2u, 0u, &waste) == STFS_OK);
    L_EXPECT(waste.reserved_clusters == 2u);
    L_EXPECT(waste.reserved_clusters != pick.reserved_clusters);
    L_EXPECT((waste.start_cluster + waste.clusters + waste.reserved_clusters - 1u) == 6u);

    /* 延迟释放的簇**绝不允许**被选中：从 9 起找 2 个连续 ⇒ 必须跳过 10。 */
    L_EXPECT(stfs_prog_region_select(st, 16u, 9u, 2u, 0u, 1u, &pick) == STFS_OK);
    L_EXPECT(pick.start_cluster == 11u);
    L_EXPECT(pick.contiguous == 1u);

    /* 找不到足够长的连续区 ⇒ NO_SPACE（不截断、不部分生效）。 */
    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 15u, 0u, 1u, &pick) == STFS_ERR_NO_SPACE);
    L_EXPECT(stfs_prog_region_select(st, 16u, 16u, 1u, 0u, 1u, &pick) == STFS_ERR_INVALID_ARG);
    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 0u, 0u, 1u, &pick) == STFS_ERR_INVALID_ARG);
    L_EXPECT(stfs_prog_region_select(NULL, 16u, 0u, 1u, 0u, 1u, &pick) == STFS_ERR_INVALID_ARG);
    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 1u, 0u, 1u, NULL) == STFS_ERR_INVALID_ARG);

    L_MARK("AC-90.6", before, "程序文件区紧凑排列：无预留浪费、取最早连续段、跳过延迟释放簇");
}

/* ================================================================== */
/* AC-90.7  写区按普通块规则（有预留与间隔）                           */
/* ================================================================== */

static void t_ac90_7_write_region(void)
{
    stfs_prog_place_request_t req;
    stfs_prog_place_plan_t    plan;
    stfs_prog_region_pick_t   pick;
    stfs_prog_region_pick_t   tight;
    static stfs_cluster_state_t st[16];
    uint64_t i;
    int before = l_fails;

    req.struct_size = (uint32_t)sizeof(req);
    req.reserved0 = 0u;
    req.file_bytes = 2u * 4096u;
    req.is_kernel_file = 0u;
    req.is_program_file = 0u;          /* 非程序 ⇒ 写区 */
    req.reserved1[0] = req.reserved1[1] = req.reserved1[2] = 0u;
    req.reserved1[3] = req.reserved1[4] = req.reserved1[5] = 0u;

    L_EXPECT(stfs_prog_place_plan(&req, 4096u, &plan) == STFS_OK);
    L_EXPECT(plan.region == (uint32_t)STFS_PROG_REGION_WRITE);
    L_EXPECT(plan.no_reserve == 0u);            /* ← AC-90.7：写区**有**预留 */
    L_EXPECT(plan.long_term_stable == 0u);
    L_EXPECT(plan.required_clusters == 2u);

    fill_free(st, 16u);
    st[0] = STFS_CLUSTER_USED;
    st[1] = STFS_CLUSTER_USED;
    st[2] = STFS_CLUSTER_USED;

    /* 写区：2 个簇主体 + 2 个簇预留，且预留**与主体连续**。 */
    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 2u, 2u, 0u, &pick) == STFS_OK);
    L_EXPECT(pick.start_cluster == 3u);
    L_EXPECT(pick.clusters == 2u);
    L_EXPECT(pick.reserved_clusters == 2u);     /* ← 有预留 */
    L_EXPECT(pick.contiguous == 1u);
    L_EXPECT((pick.start_cluster + pick.clusters + pick.reserved_clusters - 1u) == 6u);

    /* 差分对照：把写区当紧凑区（不给预留）⇒ reserved 为 0，与实测不同 ⇒ 判据可分辨。 */
    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 2u, 2u, 1u, &tight) == STFS_OK);
    L_EXPECT(tight.reserved_clusters == 0u);
    L_EXPECT(tight.reserved_clusters != pick.reserved_clusters);

    /* **预留必须连续**：全表共 3 个空闲簇（0 / 2 / 4），但**最长连续区只有 1 个簇**
     * ⇒ 主体放得下、预留放不下 ⇒ NO_SPACE。这条断言把"有间隔就行"的误读挡在门外
     * （否则"预留"会退化成"随便再找几个空簇"）。 */
    fill_free(st, 16u);
    st[1] = STFS_CLUSTER_USED;
    st[3] = STFS_CLUSTER_USED;
    for (i = 5u; i < 16u; ++i) {
        st[i] = STFS_CLUSTER_USED;
    }
    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 1u, 2u, 0u, &pick) == STFS_ERR_NO_SPACE);
    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 1u, 1u, 0u, &pick) == STFS_ERR_NO_SPACE);
    L_EXPECT(stfs_prog_region_select(st, 16u, 0u, 1u, 0u, 1u, &pick) == STFS_OK);
    L_EXPECT(pick.start_cluster == 0u);
    L_EXPECT(pick.reserved_clusters == 0u);

    L_MARK("AC-90.7", before, "写区按普通块规则：有预留（且预留必须与主体连续）");
}

/* ================================================================== */
/* AC-90.8  > 64 MB 大文件独立成块且物理连续                           */
/* ================================================================== */

#define L_BIG_CLUSTERS 16640u     /* ceil(65 MiB / 4096) */
#define L_BIG_TABLE   17000u

static void t_ac90_8_large_contiguous(void)
{
    stfs_prog_place_request_t req;
    stfs_prog_place_plan_t    plan;
    stfs_prog_region_pick_t   pick;
    static stfs_cluster_state_t st[L_BIG_TABLE];
    uint64_t i;
    int before = l_fails;

    /* 边界：**恰好** 64 MB **不**算大文件（开发包写的是 "> 64 MB"）。 */
    req.struct_size = (uint32_t)sizeof(req);
    req.reserved0 = 0u;
    req.is_kernel_file = 0u;
    req.is_program_file = 1u;
    req.reserved1[0] = req.reserved1[1] = req.reserved1[2] = 0u;
    req.reserved1[3] = req.reserved1[4] = req.reserved1[5] = 0u;

    req.file_bytes = STFS_PROG_LARGE_FILE_BYTES;
    L_EXPECT(stfs_prog_place_plan(&req, 4096u, &plan) == STFS_OK);
    L_EXPECT(plan.dedicated_block == 0u);
    L_EXPECT(plan.contiguous == 0u);

    /* 64 MB + 1 字节 ⇒ 独立成块 + 物理连续。 */
    req.file_bytes = STFS_PROG_LARGE_FILE_BYTES + 1u;
    L_EXPECT(stfs_prog_place_plan(&req, 4096u, &plan) == STFS_OK);
    L_EXPECT(plan.dedicated_block == 1u);
    L_EXPECT(plan.contiguous == 1u);
    L_EXPECT(plan.region == (uint32_t)STFS_PROG_REGION_PROGRAM);
    L_EXPECT(plan.no_reserve == 1u);

    /* 65 MiB ⇒ 需要 16640 个簇，且选中区间必须**逐个相邻**。 */
    req.file_bytes = 65u * 1024u * 1024u;
    L_EXPECT(stfs_prog_place_plan(&req, 4096u, &plan) == STFS_OK);
    L_EXPECT(plan.required_clusters == (uint64_t)L_BIG_CLUSTERS);
    L_EXPECT(plan.dedicated_block == 1u);

    fill_free(st, L_BIG_TABLE);
    st[0] = STFS_CLUSTER_USED;      /* 前面塞一个已用簇：必须从 1 开始 */
    st[1] = STFS_CLUSTER_USED;
    L_EXPECT(stfs_prog_region_select(st, L_BIG_TABLE, 0u, plan.required_clusters,
                                     0u, 1u, &pick) == STFS_OK);
    L_EXPECT(pick.start_cluster == 2u);
    L_EXPECT(pick.clusters == plan.required_clusters);
    L_EXPECT(pick.contiguous == 1u);
    L_EXPECT((pick.start_cluster + pick.clusters - 1u) == (2u + (uint64_t)L_BIG_CLUSTERS - 1u));

    /* 逐个相邻：区间内**一个洞都没有**（这就是"物理连续"的字面判据）。 */
    {
        uint64_t holes = 0u;
        for (i = pick.start_cluster; i < pick.start_cluster + pick.clusters; ++i) {
            if (st[i] != STFS_CLUSTER_FREE) {
                holes++;
            }
        }
        L_EXPECT(holes == 0u);
    }

    /* 差分对照：把"逐簇各挑一个空闲簇"的**非连续**做法当场算出来（跳过中间的已用簇）
     * ⇒ 它选中的集合中间**有洞**，与我们的"一个洞都没有"可分辨。 */
    {
        uint64_t scattered[5];
        uint64_t k = 0u;
        uint64_t idx;
        st[5] = STFS_CLUSTER_USED;              /* 在 5 处挖一个洞 */
        for (idx = 0u; (idx < L_BIG_TABLE) && (k < 5u); ++idx) {
            if (st[idx] == STFS_CLUSTER_FREE) {
                scattered[k] = idx;
                k++;
            }
        }
        L_EXPECT(k == 5u);
        L_EXPECT((scattered[0] + 1u) == scattered[1]);      /* 2 / 3 是挨着的 */
        L_EXPECT((scattered[2] + 1u) != scattered[3]);      /* 4 与 6 之间**有洞** */
        L_EXPECT(scattered[2] == 4u && scattered[3] == 6u);
        /* 而我们的做法在这张表上仍然给出**无洞**区间（从 6 开始）。 */
        L_EXPECT(stfs_prog_region_select(st, L_BIG_TABLE, 0u, 5u, 0u, 1u, &pick) == STFS_OK);
        L_EXPECT(pick.start_cluster == 6u);
        L_EXPECT(pick.clusters == 5u);
        L_EXPECT(pick.contiguous == 1u);
        L_EXPECT((pick.start_cluster + pick.clusters - 1u) == 10u);
    }

    L_MARK("AC-90.8", before, "> 64 MB 独立成块且物理连续（= 64 MB 不触发；区间内零洞）");
}

/* ================================================================== */
/* AC-90.12  可引导卷上内核文件进长期稳定连续区（LBA 稳定性）           */
/* ================================================================== */

static void t_ac90_12_kernel_stable(void)
{
    stfs_prog_place_request_t req;
    stfs_prog_place_plan_t    plan;
    stfs_prog_region_pick_t   pick;
    stfs_defrag_result_t      res;
    stfs_defrag_request_t     raw;
    static stfs_cluster_state_t st[32];
    static stfs_cluster_state_t blk_boot[8];
    static stfs_cluster_state_t blk_data[8];
    static stfs_cluster_state_t blk_gateoff[8];
    uint64_t i;
    int before = l_fails;

    req.struct_size = (uint32_t)sizeof(req);
    req.reserved0 = 0u;
    req.file_bytes = 6u * 4096u;
    req.is_kernel_file = 1u;                /* 内核文件 */
    req.is_program_file = 0u;
    req.reserved1[0] = req.reserved1[1] = req.reserved1[2] = 0u;
    req.reserved1[3] = req.reserved1[4] = req.reserved1[5] = 0u;

    /* 计划：内核区 = 独立成块 + 连续 + **长期稳定** + 无预留。 */
    L_EXPECT(stfs_prog_place_plan(&req, 4096u, &plan) == STFS_OK);
    L_EXPECT(plan.region == (uint32_t)STFS_PROG_REGION_KERNEL);
    L_EXPECT(plan.long_term_stable == 1u);     /* ← AC-90.12 的核心 */
    L_EXPECT(plan.dedicated_block == 1u);
    L_EXPECT(plan.contiguous == 1u);
    L_EXPECT(plan.no_reserve == 1u);
    L_EXPECT(plan.required_clusters == 6u);

    /* "一开始就放到连续区"：前两簇已用 ⇒ 从 2 起取 6 个连续簇。 */
    fill_free(st, 32u);
    st[0] = STFS_CLUSTER_USED;
    st[1] = STFS_CLUSTER_USED;
    st[8] = STFS_CLUSTER_DELAYED;
    L_EXPECT(stfs_prog_region_select(st, 32u, 0u, plan.required_clusters, 0u, 1u, &pick)
             == STFS_OK);
    L_EXPECT(pick.start_cluster == 2u);
    L_EXPECT(pick.clusters == 6u);
    L_EXPECT(pick.contiguous == 1u);

    /* ---- 跨包：把"这一段就是内核文件的连续区"交给包 70 的整理面，
     *      并**故意**给最宽松的允许位（allow_kernel_file_move = 1）---- */
    for (i = 0u; i < 8u; ++i) {
        blk_boot[i] = STFS_CLUSTER_USED;
        blk_data[i] = STFS_CLUSTER_USED;
        blk_gateoff[i] = STFS_CLUSTER_USED;
    }

    L_EXPECT(stfs_prog_kernel_placement_stable(&pick, 42u, STFS_VOLUME_BOOTABLE,
                                               blk_boot, 6u, &res) == STFS_OK);
    L_EXPECT(res.kernel_file == 1u);
    L_EXPECT(res.migrated == 0u);                                  /* ← 可引导卷：不迁移 */
    L_EXPECT(res.old_lba == pick.start_cluster);
    L_EXPECT(res.new_lba == pick.start_cluster);                   /* ← LBA **稳定** */
    L_EXPECT(res.old_block_released == 0u);
    L_EXPECT(res.old_block_readable == 1u);
    {
        uint64_t changed = 0u;
        for (i = 0u; i < 6u; ++i) {
            if (blk_boot[i] != STFS_CLUSTER_USED) {
                changed++;
            }
        }
        L_EXPECT(changed == 0u);        /* 闸门路径不释放旧块：占用表一字未改 */
    }

    /* ---- 差分对照 ①：**数据盘**上包 70 的闸门不生效 ⇒ 内核文件确实会迁移（判据不是"一律不迁"）。
     * 直接调包 70 的整理面来钉这条事实：90 的 `kernel_placement_stable()` 是**判断**入口，
     * 不该带"在数据卷上真的搬块并释放"的写权限（2026-11-12 收窄，见其头注释）。 ---- */
    raw.kind = STFS_VOLUME_DATA;
    raw.file_id = 42u;
    raw.old_lba = pick.start_cluster;
    raw.new_lba = pick.start_cluster + 1024u;
    raw.old_block_states = blk_data;
    raw.old_block_clusters = 6u;
    raw.is_kernel_file = 1u;
    raw.allow_kernel_file_move = 1u;
    raw.enforce_kernel_gate = 1u;
    raw.stop_after_offset_update = 0u;
    L_EXPECT(stfs_defrag_block(&raw, &res) == STFS_BLK_OK);
    L_EXPECT(res.migrated == 1u);
    L_EXPECT(res.old_lba == pick.start_cluster);
    L_EXPECT(res.new_lba != res.old_lba);
    {
        uint64_t freed = 0u;
        for (i = 0u; i < 6u; ++i) {
            if (blk_data[i] == STFS_CLUSTER_FREE) {
                freed++;
            }
        }
        L_EXPECT(freed == 6u);          /* 迁移真的释放了旧块 */
    }

    /* ---- 差分对照 ②：把包 70 的闸门**关掉**（enforce_kernel_gate = 0）⇒
     *      同一个可引导卷 + 内核文件也会迁移 ⇒ 证明"稳定"确实来自那道闸门 ---- */
    raw.kind = STFS_VOLUME_BOOTABLE;
    raw.file_id = 42u;
    raw.old_lba = pick.start_cluster;
    raw.new_lba = pick.start_cluster + 1024u;
    raw.old_block_states = blk_gateoff;
    raw.old_block_clusters = 6u;
    raw.is_kernel_file = 1u;
    raw.allow_kernel_file_move = 1u;
    raw.enforce_kernel_gate = 0u;       /* 负对照入口 */
    raw.stop_after_offset_update = 0u;
    L_EXPECT(stfs_defrag_block(&raw, &res) == STFS_BLK_OK);
    L_EXPECT(res.migrated == 1u);       /* 闸门一关就搬走了 ⇒ 闸门真的有牙 */
    L_EXPECT(res.new_lba != res.old_lba);

    /* 边界：非法入参一律 -20，且不改动结果区。 */
    L_EXPECT(stfs_prog_kernel_placement_stable(NULL, 42u, STFS_VOLUME_BOOTABLE,
                                               blk_boot, 6u, &res) == STFS_ERR_INVALID_ARG);
    L_EXPECT(stfs_prog_kernel_placement_stable(&pick, 42u, STFS_VOLUME_BOOTABLE,
                                               NULL, 6u, &res) == STFS_ERR_INVALID_ARG);
    L_EXPECT(stfs_prog_kernel_placement_stable(&pick, 42u, STFS_VOLUME_BOOTABLE,
                                               blk_boot, 6u, NULL) == STFS_ERR_INVALID_ARG);
    L_EXPECT(stfs_prog_kernel_placement_stable(&pick, 42u, STFS_VOLUME_BOOTABLE,
                                               blk_boot, 5u, &res) == STFS_ERR_INVALID_ARG);
    /* 收窄后的边界：**数据卷不再被接受**（此前这里会真的迁移并释放旧块、且不落脚印）。 */
    L_EXPECT(stfs_prog_kernel_placement_stable(&pick, 42u, STFS_VOLUME_DATA,
                                               blk_boot, 6u, &res) == STFS_ERR_INVALID_ARG);
    L_EXPECT(stfs_prog_kernel_placement_stable(&pick, 42u, (stfs_volume_kind_t)7,
                                               blk_boot, 6u, &res) == STFS_ERR_INVALID_ARG);

    /* 计划侧边界：空文件 / 零簇大小 / 非 2 的幂簇大小 / 非法标志位 / 空指针。 */
    {
        stfs_prog_place_request_t bad = req;
        bad.file_bytes = 0u;
        L_EXPECT(stfs_prog_place_plan(&bad, 4096u, &plan) == STFS_ERR_INVALID_ARG);
        bad = req;
        L_EXPECT(stfs_prog_place_plan(&bad, 0u, &plan) == STFS_ERR_INVALID_ARG);
        L_EXPECT(stfs_prog_place_plan(&bad, 3000u, &plan) == STFS_ERR_INVALID_ARG);
        L_EXPECT(stfs_prog_place_plan(NULL, 4096u, &plan) == STFS_ERR_INVALID_ARG);
        L_EXPECT(stfs_prog_place_plan(&bad, 4096u, NULL) == STFS_ERR_INVALID_ARG);
        bad.is_kernel_file = 2u;
        L_EXPECT(stfs_prog_place_plan(&bad, 4096u, &plan) == STFS_ERR_INVALID_ARG);
        bad = req;
        bad.is_program_file = 2u;
        L_EXPECT(stfs_prog_place_plan(&bad, 4096u, &plan) == STFS_ERR_INVALID_ARG);
        /* 内核优先于程序：两位同时置 1 ⇒ 仍是内核区。 */
        bad.is_kernel_file = 1u;
        bad.is_program_file = 1u;
        L_EXPECT(stfs_prog_place_plan(&bad, 4096u, &plan) == STFS_OK);
        L_EXPECT(plan.region == (uint32_t)STFS_PROG_REGION_KERNEL);
    }

    L_MARK("AC-90.12", before, "内核文件进长期稳定连续区；可引导卷 LBA 稳定（闸门归包 70）");
}

/* ================================================================== */
/* 具名入口（供 test_detect.c 的唯一 main 调用）                      */
/* ================================================================== */

int stfs_run_layout_tests(int *out_checks, int *out_fails)
{
    int c0 = l_checks;
    int f0 = l_fails;

    printf("---- 包 90 批 90-C：放置策略（AC-90.6 / .7 / .8 / .12，窗口外单独登记）----\n");

    t_ac90_6_program_tight();
    t_ac90_7_write_region();
    t_ac90_8_large_contiguous();
    t_ac90_12_kernel_stable();

    printf("== 包 90 批 90-C 汇总：检查 %d 项，通过 %d，失败 %d ==\n",
           l_checks - c0, (l_checks - c0) - (l_fails - f0), l_fails - f0);

    if (out_checks != NULL) { *out_checks = l_checks; }
    if (out_fails != NULL)  { *out_fails = l_fails; }
    return l_fails;
}
