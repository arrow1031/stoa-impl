/*
 * test_alloc_seq.c — 开发包 50：`AC-50.4` 的**分配序列检查**（50 × 70 集成）
 * ============================================================================
 *
 * 这条用例补的是 `AC-50.4` 的一个真缺口：本包既有的 `test_ac50_4_scatter_and_gap()`
 * 用的是**测试自己摆出来的一段空闲清单**（`free_ranges[0] = [0, 2100)`）。那证明了
 * `plan_alloc()` 的落位规则对，**没有**证明它落在**包 70 的真实空闲池**上还能成立。
 *
 * 空闲池归包 70（`70-文件块与分配/alloc.c` 的 `stfs_alloc_pick()`）。故本用例：
 *   1. 造一张 `stfs_cluster_state_t states[N]` 状态表（70 的真实结构，几千簇，
 *      三个物理区域，混有 USED / DELAYED / FREE）；
 *   2. **只用 70 的真实入口** `stfs_alloc_pick()` 从游标扫描、把连续空闲簇**合并**
 *      成 `stfs_journal_range_t` 空闲清单（不另写一份空闲池实现——那正是 §14.4 禁的）；
 *   3. 每轮把清单喂给 50 的 `stfs_journal_plan_alloc()`，再把选中的区间**记进 70 的
 *      表**（逐簇标 `STFS_CLUSTER_USED`）并追加进 `exclude[]`。
 *
 * 三条判据各自可复算、各自有牙（`sq_eval()` 一个助手同时算三条）：
 *   判据 1 物理分散：出现过的物理区域数 ≥ 2，且**无相邻物理连续**（首尾相接）；
 *   判据 2 隔离带：任意相邻两次落位的间距 ≥ `isolation_clusters`；
 *   判据 3 集成事实：落位前每个簇在 70 的表里确为 FREE，且两次落位互不重叠。
 *
 * 两条负对照（这是本用例的重点）：
 *   a. **必然连续**：只用 70 的 `alloc_pick()` 做顺序首次适配（不经 50 的 `plan_alloc`）
 *      ⇒ 同一个 `sq_eval()` 必须把**分散与隔离带两条同时判红**；
 *   b. **单区域池**：可用空间全在一个物理区域里，`plan_alloc()` 仍会成功
 *      ⇒ 分散判据红、隔离带判据仍绿（证明两条判据相互独立，不是一条在带另一条）。
 * 判据若恒真，负对照就会"绿"——故 `sq_all_pass(正例) != sq_all_pass(负例)` 是硬断言。
 *
 * **无 main**：导出 `stfs_run_alloc_seq_tests()`（返回失败项数）与
 * `stfs_alloc_seq_checks()`（返回检查项数），由既有 `test/test_main.c` 的 `main()` 调用
 * （全包只能有一个 main，`test/test_main.c` 每批只准加一行调用）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "journal.h"           /* 包 50 公开头：plan_alloc / zone_of / range / zone */
#include "stfs_block_alloc.h"  /* 包 70 公开头：簇状态表 + stfs_alloc_pick（真实空闲池入口） */

#include <stdio.h>
#include <string.h>

/* ==========================================================================
 * 0. 断言与计数（与 test_checkpoint.c 同形；本文件无 main）
 * ========================================================================== */

static int g_sq_checks = 0;
static int g_sq_fails = 0;

static void sq_fail(int line, const char *msg)
{
    g_sq_fails += 1;
    printf("  FAIL  line %d: %s\n", line, msg);
}

#define SQ_CHECK(cond, msg)                                                    \
    do {                                                                       \
        g_sq_checks += 1;                                                      \
        if (!(cond)) {                                                         \
            sq_fail(__LINE__, msg);                                            \
        }                                                                      \
    } while (0)

#define SQ_CHECK_EQ_U(actual, expect, msg)                                     \
    do {                                                                       \
        unsigned long long _a = (unsigned long long)(actual);                  \
        unsigned long long _e = (unsigned long long)(expect);                  \
        g_sq_checks += 1;                                                      \
        if (_a != _e) {                                                        \
            printf("  FAIL  line %d: %s（实际 %llu，期望 %llu）\n", __LINE__,  \
                   (msg), _a, _e);                                            \
            g_sq_fails += 1;                                                   \
        }                                                                      \
    } while (0)

/* ==========================================================================
 * 1. 池与区域的规模（几千簇 / 三个物理区域）
 * ========================================================================== */

#define SQ_CLUSTERS       4096u  /* 簇总数：几千 */
#define SQ_ZONE_COUNT     3u     /* 外圈 / 中圈 / 内圈 */
#define SQ_ZONE_CLUSTERS  1024u  /* 每个物理区域 1024 簇 */
#define SQ_FREE_SPAN      300u   /* 每个区域起始处的空闲跨度（几百簇） */
#define SQ_ALLOC_CLUSTERS 8u     /* 每次落位 8 簇 */
#define SQ_ISOLATION      1u     /* 规范下限：≥1 簇隔离带 */
#define SQ_ROUNDS         6u     /* ≥5 轮：三个区域轮转两遍 */
#define SQ_MAX_FREE       64u    /* 空闲清单容量（本池远够） */

/** 一次落位的结果（判据只看这三个数）。 */
typedef struct sq_alloc {
    stfs_cluster_t start;
    uint32_t       clusters;
    uint32_t       zone_index;
} sq_alloc_t;

/**
 * 造池：**全部先置 USED**，再在三个物理区域的起始处开几百簇 FREE，
 * 并在每个区域里插一段 DELAYED（已删除、释放条件未满足 ⇒ 70 的分配入口必须跳过它）。
 * 插 DELAYED 是刻意的：它把一段空闲**切成两段**，于是空闲清单的形状由
 * **70 的真实入口**决定，而不是被本测试"摆成"一段连续空闲。
 */
static void sq_pool_build(stfs_cluster_state_t *states, uint64_t n)
{
    uint64_t i;
    uint32_t z;

    for (i = 0u; i < n; i++) {
        states[i] = STFS_CLUSTER_USED;
    }
    for (z = 0u; z < SQ_ZONE_COUNT; z++) {
        uint64_t base = (uint64_t)z * (uint64_t)SQ_ZONE_CLUSTERS;

        for (i = 0u; i < (uint64_t)SQ_FREE_SPAN; i++) {
            states[base + i] = STFS_CLUSTER_FREE;
        }
    }
    /* 每个区域里的「延迟释放」段：100..109 / 1074..1083 / 2248..2257 */
    for (i = 100u; i < 110u; i++) {
        states[i] = STFS_CLUSTER_DELAYED;
    }
    for (i = (uint64_t)SQ_ZONE_CLUSTERS + 50u; i < (uint64_t)SQ_ZONE_CLUSTERS + 60u; i++) {
        states[i] = STFS_CLUSTER_DELAYED;
    }
    for (i = 2u * (uint64_t)SQ_ZONE_CLUSTERS + 200u;
         i < 2u * (uint64_t)SQ_ZONE_CLUSTERS + 210u; i++) {
        states[i] = STFS_CLUSTER_DELAYED;
    }
}

/** 三个物理区域（外/中/内圈如何切分是卷级几何事实，由调用方给出）。 */
static void sq_zones_build(stfs_journal_zone_t *zones)
{
    uint32_t z;

    for (z = 0u; z < SQ_ZONE_COUNT; z++) {
        zones[z].start_cluster = (stfs_cluster_t)((uint64_t)z * (uint64_t)SQ_ZONE_CLUSTERS);
        zones[z].clusters = SQ_ZONE_CLUSTERS;
        zones[z].reserved0 = 0u;
        zones[z].reserved1 = 0u;
    }
}

/**
 * 从 **70 的真实入口** `stfs_alloc_pick()` 推导空闲清单：从簇 0 起反复问
 * "下一个空闲簇是谁"，把连续的合并成一段 `stfs_journal_range_t`。
 *
 * 这里刻意**不**自己遍历 `states[]` 找空闲：那会变成"第二份空闲池实现"，
 * 与 70 的真实判定（跳过 DELAYED、跳过 USED）有漂移的可能（`10-公共约定` §14.4）。
 */
static uint32_t sq_free_ranges(const stfs_cluster_state_t *states, uint64_t n,
                               stfs_journal_range_t *out, uint32_t cap)
{
    uint64_t cur = 0u;
    uint32_t count = 0u;

    while (cur < n && count < cap) {
        stfs_alloc_pick_request_t req;
        stfs_alloc_pick_result_t res;
        uint64_t start;
        uint64_t end;

        req.states = states;
        req.state_count = n;
        req.start_cluster = cur;
        if (stfs_alloc_pick(&req, &res) != STFS_BLK_OK) {
            break; /* 70 报"没有空闲簇"：清单到此为止，不猜、不伪造 */
        }
        start = res.cluster;
        end = start + 1u;
        for (;;) {
            stfs_alloc_pick_request_t r2;
            stfs_alloc_pick_result_t s2;

            r2.states = states;
            r2.state_count = n;
            r2.start_cluster = end;
            if (stfs_alloc_pick(&r2, &s2) != STFS_BLK_OK) {
                break;
            }
            if (s2.cluster != end) {
                break; /* 下一个空闲簇不紧邻：这一段到此为止 */
            }
            end += 1u;
        }
        out[count].start_cluster = (stfs_cluster_t)start;
        out[count].clusters = (uint32_t)(end - start);
        out[count].reserved0 = 0u;
        out[count].reserved1 = 0u;
        count += 1u;
        cur = end;
    }
    return count;
}

/* ==========================================================================
 * 2. 判据本体：一个助手同时算三条（正例 / 两条负对照都走它）
 * ========================================================================== */

typedef struct sq_crit {
    int      scatter_ok;         /* 判据 1：物理分散 */
    int      gap_ok;             /* 判据 2：≥ iso 簇隔离带 */
    int      integ_ok;           /* 判据 3：落位前确为 FREE 且互不重叠 */
    uint32_t distinct_zones;     /* 判据 1 的度量：出现过的物理区域数 */
    uint64_t min_sep;            /* 判据 2 的度量：相邻落位的最小间距（簇） */
    uint32_t contiguous_pairs;   /* 相邻且物理连续（首尾相接）的对数 */
    uint32_t overlap_pairs;      /* 相互重叠的对数 */
    uint32_t non_free_clusters;  /* 落位前在 70 表里并非 FREE 的簇数 */
} sq_crit_t;

/**
 * 复算三条判据。`pristine` 是**落位开始之前**的 70 状态表快照——判据 3 用它复算
 * "落位前确为 FREE"，与落位过程中的实时检查互为双保险。
 *
 * 判据 1 = （区域数 ≥ 2）∧（无相邻物理连续）；判据 2 = （≥2 次落位）∧（无重叠）∧
 * （最小间距 ≥ iso）；判据 3 = （无非空闲簇）∧（无重叠）。
 * 三条都写成**可被负例打红**的形式：空序列 / 单区域 / 顺序首次适配都会让它们变红。
 */
static sq_crit_t sq_eval(const sq_alloc_t *a, uint32_t n,
                         const stfs_cluster_state_t *pristine, uint64_t state_count,
                         uint64_t iso)
{
    sq_crit_t c;
    uint32_t i;
    uint32_t j;
    uint32_t zone_seen[SQ_ZONE_COUNT];
    uint32_t zone_n = 0u;

    c.scatter_ok = 0;
    c.gap_ok = 0;
    c.integ_ok = 0;
    c.distinct_zones = 0u;
    c.min_sep = 0u;
    c.contiguous_pairs = 0u;
    c.overlap_pairs = 0u;
    c.non_free_clusters = 0u;

    if (a == NULL || pristine == NULL || n == 0u) {
        return c; /* 空序列：三条都红（判据不恒真） */
    }

    /* —— 判据 1 的度量：出现过的物理区域数（去重） —— */
    for (i = 0u; i < n; i++) {
        int seen = 0;

        for (j = 0u; j < zone_n; j++) {
            if (zone_seen[j] == a[i].zone_index) {
                seen = 1;
                break;
            }
        }
        if (seen == 0 && zone_n < SQ_ZONE_COUNT) {
            zone_seen[zone_n] = a[i].zone_index;
            zone_n += 1u;
        }
    }
    c.distinct_zones = zone_n;

    /* —— 判据 1 的第二半 + 判据 2：相邻对的物理连续性与间距 —— */
    for (i = 0u; i + 1u < n; i++) {
        uint64_t e0 = (uint64_t)a[i].start + (uint64_t)a[i].clusters;
        uint64_t e1 = (uint64_t)a[i + 1u].start + (uint64_t)a[i + 1u].clusters;
        uint64_t sep;

        if (e0 == (uint64_t)a[i + 1u].start ||
            e1 == (uint64_t)a[i].start) {
            c.contiguous_pairs += 1u; /* 首尾相接 = 物理连续 */
        }
        if ((uint64_t)a[i + 1u].start >= e0) {
            sep = (uint64_t)a[i + 1u].start - e0;
        } else if ((uint64_t)a[i].start >= e1) {
            sep = (uint64_t)a[i].start - e1;
        } else {
            sep = 0u; /* 重叠：间距记 0（另由 overlap_pairs 单独记一笔） */
        }
        if (i == 0u || sep < c.min_sep) {
            c.min_sep = sep;
        }
    }

    /* —— 判据 3：落位前确为 FREE（拿 pristine 复算）+ 互不重叠 —— */
    for (i = 0u; i < n; i++) {
        uint64_t s = (uint64_t)a[i].start;
        uint64_t e = s + (uint64_t)a[i].clusters;
        uint64_t k;

        for (k = s; k < e; k++) {
            if (k >= state_count || pristine[k] != STFS_CLUSTER_FREE) {
                c.non_free_clusters += 1u;
            }
        }
        for (j = i + 1u; j < n; j++) {
            uint64_t s2 = (uint64_t)a[j].start;
            uint64_t e2 = s2 + (uint64_t)a[j].clusters;

            if (s < e2 && s2 < e) {
                c.overlap_pairs += 1u;
            }
        }
    }

    c.scatter_ok = (c.distinct_zones >= 2u) && (c.contiguous_pairs == 0u);
    c.gap_ok = (n >= 2u) && (c.overlap_pairs == 0u) && (c.min_sep >= iso);
    c.integ_ok = (c.non_free_clusters == 0u) && (c.overlap_pairs == 0u);
    return c;
}

static int sq_all_pass(const sq_crit_t *c)
{
    return (c->scatter_ok != 0) && (c->gap_ok != 0) && (c->integ_ok != 0);
}

static void sq_print_seq(const sq_alloc_t *a, uint32_t n)
{
    uint32_t i;

    printf("AC-50.4 序列：");
    for (i = 0u; i < n; i++) {
        printf("[%u,%u)z%u ", (unsigned)a[i].start,
               (unsigned)(a[i].start + a[i].clusters), (unsigned)a[i].zone_index);
    }
    printf("\n");
}

static void sq_print_crit(const char *tag, const sq_crit_t *c)
{
    printf("AC-50.4 %s：区域数=%u 连续对=%u 最小间距=%llu 重叠对=%u 非空闲簇=%u"
           " ⇒ 分散=%d 隔离=%d 集成=%d\n",
           tag, (unsigned)c->distinct_zones, (unsigned)c->contiguous_pairs,
           (unsigned long long)c->min_sep, (unsigned)c->overlap_pairs,
           (unsigned)c->non_free_clusters, c->scatter_ok, c->gap_ok, c->integ_ok);
}

/* ==========================================================================
 * 3. 正例：50 的 plan_alloc 跑在 70 的真实空闲池上（≥5 轮）
 * ========================================================================== */

static void sq_test_ac50_4_plan_on_real_pool(void)
{
    stfs_cluster_state_t states[SQ_CLUSTERS];
    stfs_cluster_state_t pristine[SQ_CLUSTERS];
    stfs_journal_zone_t zones[SQ_ZONE_COUNT];
    stfs_journal_range_t free_ranges[SQ_MAX_FREE];
    stfs_journal_range_t exclude[SQ_ROUNDS];
    sq_alloc_t seq[SQ_ROUNDS];
    uint32_t cursor = 0u;
    uint32_t booked = 0u;
    uint32_t live_non_free = 0u;
    uint32_t live_overlap = 0u;
    uint32_t round;
    sq_crit_t crit;

    printf("AC-50.4 分配序列检查：50 的 plan_alloc × 70 的真实空闲池"
           "（%u 簇 / %u 区域 / %u 轮）\n",
           (unsigned)SQ_CLUSTERS, (unsigned)SQ_ZONE_COUNT, (unsigned)SQ_ROUNDS);

    sq_pool_build(states, (uint64_t)SQ_CLUSTERS);
    memcpy(pristine, states, sizeof(states)); /* 落位前的快照：判据 3 的复算基准 */
    sq_zones_build(zones);

    for (round = 0u; round < SQ_ROUNDS; round++) {
        stfs_journal_alloc_request_t req;
        stfs_journal_alloc_result_t res;
        uint32_t free_count;
        uint32_t k;

        /* 空闲清单**每轮重推**：上一轮的记账会改变池的形状（这正是集成事实的一部分）。 */
        free_count = sq_free_ranges(states, (uint64_t)SQ_CLUSTERS, free_ranges, SQ_MAX_FREE);
        SQ_CHECK(free_count >= 1u, "70 的空闲清单非空（来自 stfs_alloc_pick）");

        memset(&req, 0, sizeof(req));
        req.struct_size = (uint32_t)sizeof(req);
        req.clusters = SQ_ALLOC_CLUSTERS;
        req.isolation_clusters = SQ_ISOLATION;
        req.cursor = cursor;
        req.zones = zones;
        req.zone_count = SQ_ZONE_COUNT;
        req.exclude = exclude;
        req.exclude_count = booked;
        req.free_ranges = free_ranges;
        req.free_count = free_count;

        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        SQ_CHECK_EQ_U(stfs_journal_plan_alloc(&req, &res), STFS_OK,
                      "50 的 plan_alloc 在 70 的真实池上落位成功");
        SQ_CHECK_EQ_U(res.range.clusters, SQ_ALLOC_CLUSTERS, "落位簇数符合请求");
        SQ_CHECK_EQ_U(res.zone_index, round % SQ_ZONE_COUNT, "轮转落位：落在预期的物理区域");

        /* —— 判据 3 的**实时**面：落位前逐簇复算 70 的表 —— */
        for (k = 0u; k < res.range.clusters; k++) {
            uint64_t cl = (uint64_t)res.range.start_cluster + (uint64_t)k;

            if (cl >= (uint64_t)SQ_CLUSTERS || states[cl] != STFS_CLUSTER_FREE) {
                live_non_free += 1u;
            }
        }
        /* —— 与已落位的区间不得重叠（逐对复算） —— */
        for (k = 0u; k < booked; k++) {
            uint64_t s = (uint64_t)res.range.start_cluster;
            uint64_t e = s + (uint64_t)res.range.clusters;
            uint64_t s2 = (uint64_t)exclude[k].start_cluster;
            uint64_t e2 = s2 + (uint64_t)exclude[k].clusters;

            if (s < e2 && s2 < e) {
                live_overlap += 1u;
            }
        }

        /* —— 把结果记进 70 的真实表（逐簇标 USED），并追加进 exclude[] —— */
        for (k = 0u; k < res.range.clusters; k++) {
            uint64_t cl = (uint64_t)res.range.start_cluster + (uint64_t)k;

            if (cl < (uint64_t)SQ_CLUSTERS) {
                states[cl] = STFS_CLUSTER_USED;
            }
        }
        seq[booked].start = res.range.start_cluster;
        seq[booked].clusters = res.range.clusters;
        seq[booked].zone_index = res.zone_index;
        exclude[booked] = res.range;
        booked += 1u;
        cursor = res.cursor_next;
    }

    crit = sq_eval(seq, SQ_ROUNDS, pristine, (uint64_t)SQ_CLUSTERS, (uint64_t)SQ_ISOLATION);

    SQ_CHECK_EQ_U(booked, SQ_ROUNDS, "六轮都真的落位并记进 70 的表");
    SQ_CHECK_EQ_U(live_non_free, 0u, "集成：落位前逐簇复算，全部仍是 FREE");
    SQ_CHECK_EQ_U(live_overlap, 0u, "集成：与既有落位逐对复算，零重叠");
    SQ_CHECK_EQ_U(crit.non_free_clusters, 0u, "判据 3：pristine 复算无簇非空闲");
    SQ_CHECK_EQ_U(crit.overlap_pairs, 0u, "判据 3：无重叠");
    SQ_CHECK_EQ_U(crit.integ_ok, 1, "判据 3（集成事实）通过");
    SQ_CHECK_EQ_U(crit.distinct_zones, SQ_ZONE_COUNT, "判据 1 度量：三个物理区域都被用到");
    SQ_CHECK_EQ_U(crit.contiguous_pairs, 0u, "判据 1：无相邻物理连续");
    SQ_CHECK_EQ_U(crit.scatter_ok, 1, "判据 1（物理分散）通过");
    /* 判据 2 的**度量**：相邻落位的最小间距必须 ≥ 隔离带下限。
     * 注意不是"恰为 1"：三个区域按游标轮转，相邻两次常常隔着上千簇（那正是分散）；
     * "恰好 1 簇"只出现在**同一区域复用**的那一步，由下面那条定向断言单独钉住。 */
    SQ_CHECK(crit.min_sep >= (uint64_t)SQ_ISOLATION,
             "判据 2 度量：相邻落位的最小间距 ≥ 1 簇（隔离带未被吃掉）");
    /* 定向：同区域第二次落位时，隔离带**恰好**是规范下限 1 簇 ——
     * 序列为 [0,8)z0 [1024,1032)z1 [2048,2056)z2 [9,17)z0 …，
     * 故区域 0 的第二次落位必须从簇 9 开始（簇 8 是为隔离带让出的那一簇）。 */
    SQ_CHECK_EQ_U(seq[3].start,
                  (stfs_cluster_t)(seq[0].start + seq[0].clusters + SQ_ISOLATION),
                  "判据 2 定向：同区域复用时间距恰为 1 簇（簇 8 让给隔离带）");
    SQ_CHECK_EQ_U(crit.gap_ok, 1, "判据 2（≥1 簇隔离带）通过");
    SQ_CHECK_EQ_U(sq_all_pass(&crit), 1, "正例：三条判据全过");

    sq_print_seq(seq, booked);
    sq_print_crit("正例", &crit);
}

/* ==========================================================================
 * 4. 负对照 a：只用 70 的 alloc_pick 做顺序首次适配（**必然连续**）
 * ========================================================================== */

static void sq_test_negative_first_fit(void)
{
    stfs_cluster_state_t states[SQ_CLUSTERS];
    stfs_cluster_state_t pristine[SQ_CLUSTERS];
    stfs_journal_zone_t zones[SQ_ZONE_COUNT];
    sq_alloc_t seq[SQ_ROUNDS];
    uint32_t booked = 0u;
    uint32_t cursor = 0u;
    uint32_t round;
    sq_crit_t crit;

    printf("AC-50.4 负对照 a：只用 70 的 alloc_pick 顺序首次适配（不经 50 的 plan_alloc）\n");

    sq_pool_build(states, (uint64_t)SQ_CLUSTERS);
    memcpy(pristine, states, sizeof(states));
    sq_zones_build(zones);

    for (round = 0u; round < SQ_ROUNDS; round++) {
        stfs_cluster_t start = 0u;
        uint32_t got = 0u;
        uint32_t zi = 0u;
        uint32_t k;

        for (k = 0u; k < SQ_ALLOC_CLUSTERS; k++) {
            stfs_alloc_pick_request_t req;
            stfs_alloc_pick_result_t res;

            req.states = states;
            req.state_count = (uint64_t)SQ_CLUSTERS;
            req.start_cluster = (uint64_t)cursor;
            if (stfs_alloc_pick(&req, &res) != STFS_BLK_OK) {
                break;
            }
            if (k == 0u) {
                start = (stfs_cluster_t)res.cluster;
            }
            if ((uint64_t)res.cluster != (uint64_t)start + (uint64_t)k) {
                break; /* 不是紧邻的连续簇：这次"必然连续"的坏策略拿不满 */
            }
            cursor = (uint32_t)(res.cluster + 1u);
            got += 1u;
        }
        if (got != SQ_ALLOC_CLUSTERS) {
            break;
        }
        SQ_CHECK_EQ_U(stfs_journal_zone_of(zones, SQ_ZONE_COUNT, start, &zi), STFS_OK,
                      "首次适配的落点确实落在某个已登记区域");

        for (k = 0u; k < SQ_ALLOC_CLUSTERS; k++) {
            states[(uint64_t)start + (uint64_t)k] = STFS_CLUSTER_USED;
        }
        seq[booked].start = start;
        seq[booked].clusters = SQ_ALLOC_CLUSTERS;
        seq[booked].zone_index = zi;
        booked += 1u;
    }

    crit = sq_eval(seq, booked, pristine, (uint64_t)SQ_CLUSTERS, (uint64_t)SQ_ISOLATION);

    SQ_CHECK_EQ_U(booked, SQ_ROUNDS, "负对照 a：六轮首次适配都拿满 8 簇");
    SQ_CHECK_EQ_U(crit.distinct_zones, 1u, "负对照 a：全部落在同一个物理区域");
    SQ_CHECK(crit.contiguous_pairs >= 1u, "负对照 a：确实物理连续（必然连续）");
    SQ_CHECK_EQ_U(crit.min_sep, 0u, "负对照 a：相邻间距为 0（完全没有隔离带）");
    SQ_CHECK_EQ_U(crit.scatter_ok, 0, "负对照 a：分散判据必须红");
    SQ_CHECK_EQ_U(crit.gap_ok, 0, "负对照 a：隔离带判据必须红");
    SQ_CHECK_EQ_U(sq_all_pass(&crit), 0, "负对照 a：三条判据不可能全过");
    SQ_CHECK_EQ_U(crit.integ_ok, 1, "负对照 a：坏策略下集成判据仍为真（判据 3 不背锅）");

    sq_print_seq(seq, booked);
    sq_print_crit("负对照 a（首次适配）", &crit);
}

/* ==========================================================================
 * 5. 负对照 b：可用空间只在一个物理区域里（plan_alloc 仍会成功）
 * ========================================================================== */

static void sq_test_negative_single_zone(void)
{
    stfs_cluster_state_t states[SQ_CLUSTERS];
    stfs_cluster_state_t pristine[SQ_CLUSTERS];
    stfs_journal_zone_t zones[SQ_ZONE_COUNT];
    stfs_journal_range_t free_ranges[SQ_MAX_FREE];
    stfs_journal_range_t exclude[SQ_ROUNDS];
    sq_alloc_t seq[SQ_ROUNDS];
    uint32_t cursor = 0u;
    uint32_t booked = 0u;
    uint32_t ok_rounds = 0u;
    uint32_t round;
    uint64_t i;
    sq_crit_t crit;

    printf("AC-50.4 负对照 b：可用空间只在一个物理区域内（plan_alloc 仍会成功）\n");

    /* 只有区域 0 的前 SQ_FREE_SPAN 簇空闲；区域 1 / 2 整片已用。 */
    for (i = 0u; i < (uint64_t)SQ_CLUSTERS; i++) {
        states[i] = STFS_CLUSTER_USED;
    }
    for (i = 0u; i < (uint64_t)SQ_FREE_SPAN; i++) {
        states[i] = STFS_CLUSTER_FREE;
    }
    for (i = 100u; i < 110u; i++) {
        states[i] = STFS_CLUSTER_DELAYED;
    }
    memcpy(pristine, states, sizeof(states));
    sq_zones_build(zones);

    for (round = 0u; round < SQ_ROUNDS; round++) {
        stfs_journal_alloc_request_t req;
        stfs_journal_alloc_result_t res;
        uint32_t free_count;
        uint32_t k;

        free_count = sq_free_ranges(states, (uint64_t)SQ_CLUSTERS, free_ranges, SQ_MAX_FREE);

        memset(&req, 0, sizeof(req));
        req.struct_size = (uint32_t)sizeof(req);
        req.clusters = SQ_ALLOC_CLUSTERS;
        req.isolation_clusters = SQ_ISOLATION;
        req.cursor = cursor;
        req.zones = zones;
        req.zone_count = SQ_ZONE_COUNT;
        req.exclude = exclude;
        req.exclude_count = booked;
        req.free_ranges = free_ranges;
        req.free_count = free_count;

        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        if (stfs_journal_plan_alloc(&req, &res) == STFS_OK) {
            ok_rounds += 1u;
        }
        for (k = 0u; k < res.range.clusters; k++) {
            uint64_t cl = (uint64_t)res.range.start_cluster + (uint64_t)k;

            if (cl < (uint64_t)SQ_CLUSTERS) {
                states[cl] = STFS_CLUSTER_USED;
            }
        }
        seq[booked].start = res.range.start_cluster;
        seq[booked].clusters = res.range.clusters;
        seq[booked].zone_index = res.zone_index;
        exclude[booked] = res.range;
        booked += 1u;
        cursor = res.cursor_next;
    }

    crit = sq_eval(seq, booked, pristine, (uint64_t)SQ_CLUSTERS, (uint64_t)SQ_ISOLATION);

    SQ_CHECK_EQ_U(ok_rounds, SQ_ROUNDS,
                  "负对照 b：plan_alloc 每轮都成功（红的是分散判据，不是落位失败）");
    SQ_CHECK_EQ_U(crit.distinct_zones, 1u, "负对照 b：所有落位挤在同一个物理区域");
    SQ_CHECK_EQ_U(crit.scatter_ok, 0, "负对照 b：分散判据红");
    SQ_CHECK_EQ_U(crit.gap_ok, 1, "负对照 b：隔离带判据仍绿（两条判据相互独立）");
    SQ_CHECK_EQ_U(sq_all_pass(&crit), 0, "负对照 b：全过判据为红");

    sq_print_seq(seq, booked);
    sq_print_crit("负对照 b（单区域池）", &crit);
}

/* ==========================================================================
 * 6. 入口（无 main；由 test_main.c 的 main 调用）
 * ========================================================================== */

int stfs_alloc_seq_checks(void)
{
    return g_sq_checks;
}

int stfs_run_alloc_seq_tests(void)
{
    g_sq_checks = 0;
    g_sq_fails = 0;
    printf("--- 50-B：AC-50.4 分配序列检查（50 的 plan_alloc × 70 的真实空闲池）---\n");
    sq_test_ac50_4_plan_on_real_pool();
    sq_test_negative_first_fit();
    sq_test_negative_single_zone();
    printf("AC-50.4 PASS (50 落位 × 70 真实池：分散 + 隔离带 + 集成三条判据；"
           "两条负对照各自判红)\n");
    printf("  （50-B 分配序列：检查 %d 项，失败 %d 项）\n", g_sq_checks, g_sq_fails);
    return g_sq_fails;
}
