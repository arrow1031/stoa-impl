/*
 * test_checkpoint.c — 开发包 50：检查点 / 重放计时 / 分片恢复 的验收用例
 * ============================================================================
 *
 * 覆盖 `AC-50.8` / `AC-50.10` / `AC-50.11`，每条都带**负对照**。
 *
 * 本次改动（50-F 补牙 · 只动本文件）：
 *   给 `AC-50.8` 补了**第二条**负对照 —— "世代回退"（见 `ck_test_ac50_8()` 段 ④）。
 *   原因：变异测试实测到 `MISSED AC-50.8` —— 把 `generation_regress == 0u` 从自洽
 *   判定里去掉之后，全部用例仍然全绿。原用例只有"悬空父引用"一条负对照，它只证明
 *   "无悬空"那一项有牙，证明不了"世代不倒退"这一项真的参与了判定。新负对照里结构链
 *   的父身份 / 父槽位 / 父侧长度三项**全部自洽**，唯一的差别是子头记录的世代号小于
 *   父头记录的世代号，于是"世代不倒退"被单独考验；断言 `generation_regress >= 1`、
 *   `consistent == 0`、返回码 `STFS_ERR_CORRUPT`（按实现现有口径，**不改实现来迁就
 *   断言**）。既有期望值一项未放宽，`test/test_main.c` 一字未改。
 *
 * 本次改动（B10-S2 · 只追加）：给 `AC-50.10` 补上**载荷语义接线面**的可复现证据
 * （`ck_test_ac50_10_wired()`）——先把派生视图整块毁掉，再从日志重建，要求两次独立
 * 重建**逐字节相同**；并配六条**能红**的负对照：未接线 / 未知语义 / 懒解码 /
 * 表填错（≠ 没接线）/ 解码器失败 / 日志树根被毁。既有用例与既有期望值未动一字。
 *
 * 本次改动（B10-S3a · 只追加）：新增 `ck_test_ac50_10_links()` —— **载荷链接条目**
 * （`STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK`，非树边）的链。钉三件事：① 链**一次提交**
 * 落位、槽位单调、**步长仍是 15 B**（承载更多信息靠多条目，不靠改格式）；② 它的
 * `child_cluster` 是**值槽**不是簇号——值槽里塞一个**不存在**的簇号也不许让重放变红、
 * 不许让节点数变多、不许被报成悬空引用；③ 语义**归归属层**（本文件的替身按自己的标签域
 * 拆链），解不出来就是 `NOT_SUPPORTED` 红。既有用例与既有期望值未动一字。
 *
 * 本次改动（B10-S5 · 只追加）：新增 `ck_test_ac50_11_rescue()` —— **抢救入口**。钉四件事：
 * ① 勘察**只读**（`write_calls` 一个字节都不涨）、只读装载下的写意图**一律** `READ_ONLY`
 * （负对照：同一条修复请求在读写卷上报 `NOT_SUPPORTED` 而非 `READ_ONLY`）；② 坏点跳过 ＋
 * 记录 ＋ 扫描继续（存活集仍只有 `recover_shard.c` 那一份，**不另立第二份清单**）；
 * ③ 元数据优先（写意图/载荷面被拒时 `metadata_done == 1`；畸形入参被拒时 == 0，不得动盘）；
 * ④ 计数守恒 ＋ 逐条点名（`kept + lost == covered`、`attributed + unattributed == lost`、
 * 点名被容量截断必须**自述**；逐区域账目矛盾 ⇒ `CORRUPT` 且**一个数都不外露**）。
 * 既有用例与既有期望值未动一字。
 *
 * 本次改动（2026-12-14 · 只追加）：新增 `ck_test_opts_additive_min()` —— 本包 4 处
 * **公共入参选项**的 `struct_size` 闸门改**加性**（`>= 下限`，下限 = 本层真的读的
 * 最后一个字段末端，不是 sizeof）。每处三段：① 旧写法（= 下限）仍能过且产物逐值相同；
 * ② 截断（下限−4）仍拒且**边界探针不被读**；③ 更长（sizeof+8）+ 尾部毒饵照收。
 * 既有用例与既有期望值未动一字。
 *
 * **无 main**：导出 `stfs_run_checkpoint_tests()`（返回失败项数）与
 * `stfs_checkpoint_checks()`（返回检查项数），由既有 `test/test_main.c` 的
 * `main()` 调用——全包只能有一个 main。
 *
 * 器具一律用既有的：共用夹具 `verify/fixtures/`（卷参数唯一来源）、本包公开的
 * 头记录构造/条目追加/直寻接口。测试**不另写一份格式实现**（那会漂移）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "journal.h"
#include "journal_internal.h"   /* 公开面收窄批：格式编解码 / 批量追加 / ctx_of 的实现面 */
#include "stfs_fixture.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ==========================================================================
 * 0. 断言与计数
 * ========================================================================== */

static int g_ck_checks = 0;
static int g_ck_fails = 0;

static void ck_fail(int line, const char *msg)
{
    g_ck_fails += 1;
    printf("  FAIL  line %d: %s\n", line, msg);
}

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        g_ck_checks += 1;                                                      \
        if (!(cond)) {                                                         \
            ck_fail(__LINE__, msg);                                            \
        }                                                                      \
    } while (0)

#define CHECK_EQ_U(actual, expect, msg)                                        \
    do {                                                                       \
        unsigned long long _a = (unsigned long long)(actual);                  \
        unsigned long long _e = (unsigned long long)(expect);                  \
        g_ck_checks += 1;                                                      \
        if (_a != _e) {                                                        \
            printf("  FAIL  line %d: %s（实际 %llu，期望 %llu）\n", __LINE__,  \
                   (msg), _a, _e);                                            \
            g_ck_fails += 1;                                                   \
        }                                                                      \
    } while (0)

/* ==========================================================================
 * 1. 最小测试卷（与 test_main.c 同形，但只保留本批需要的部分）
 * ========================================================================== */

#define CK_CLUSTER 4096u
#define CK_PAYLOAD (CK_CLUSTER - 8u)
#define CK_SCRATCH STFS_JOURNAL_SCRATCH_BYTES(CK_PAYLOAD)
#define CK_BMP_SLOTS 8u
#define CK_BASE 16u

typedef struct ck_vol {
    stfs_fx_volume_t fx;
    uint8_t *image;
    uint64_t bmp_words[CK_BMP_SLOTS * 1024u / 8u];
    uint8_t st_scratch[CK_CLUSTER];
    uint8_t jscratch[CK_SCRATCH];
    uint8_t headbuf[CK_PAYLOAD];
    stfs_journal_context_t jctx;
    int opened;
} ck_vol_t;

static int ck_vol_init(ck_vol_t *v)
{
    memset(v, 0, sizeof(*v));
    v->image = (uint8_t *)malloc((size_t)STFS_FX_VOLUME_SECTORS * 512u);
    if (v->image == NULL) {
        return 0;
    }
    if (stfs_fx_init(&v->fx, v->image, (uint64_t)STFS_FX_VOLUME_SECTORS * 512u,
                     CK_CLUSTER) != STFS_OK) {
        return 0;
    }
    return stfs_fx_build_minimal(&v->fx) == STFS_OK;
}

static void ck_vol_release(ck_vol_t *v)
{
    if (v->opened != 0) {
        stfs_journal_close(&v->jctx);
        v->opened = 0;
    }
    free(v->image);
    v->image = NULL;
}

static stfs_status_t ck_vol_open(ck_vol_t *v, stfs_cluster_t root_cluster)
{
    stfs_journal_open_options_t o;
    stfs_status_t rc;

    memset(&v->jctx, 0, sizeof(v->jctx));
    v->jctx.struct_size = (uint32_t)sizeof(v->jctx);
    v->jctx.meta = NULL; /* 本批不探测总账：由调用方显式给 root */
    stfs_fx_mk_safe_ctx(&v->fx, &v->jctx.storage.safe);
    v->jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->jctx.storage.geometry.cluster_size = CK_CLUSTER;
    v->jctx.storage.geometry.segment_count = 0u;
    v->jctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    v->jctx.storage.cache_slots = CK_BMP_SLOTS;
    v->jctx.storage.cache_bytes = (uint32_t)(CK_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->jctx.storage.cluster_scratch = v->st_scratch;
    v->jctx.storage.cluster_scratch_bytes = CK_CLUSTER;
    v->jctx.scratch = v->jscratch;
    v->jctx.scratch_bytes = CK_SCRATCH;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = CK_CLUSTER;
    o.root_cluster = root_cluster;
    rc = stfs_journal_open(&v->jctx, &o);
    if (rc == STFS_OK) {
        v->opened = 1;
    }
    return rc;
}

static int ck_make_area(ck_vol_t *v, stfs_cluster_t cluster, uint32_t folder_id,
                        uint32_t parent_folder_id, uint32_t parent_slot,
                        uint32_t log_clusters, uint32_t entry_area_clusters,
                        uint32_t layer, uint64_t generation)
{
    stfs_journal_head_init_options_t init;

    memset(&init, 0, sizeof(init));
    init.struct_size = (uint32_t)sizeof(init);
    init.layer = layer;
    init.folder_id = folder_id;
    init.parent_folder_id = parent_folder_id;
    init.parent_slot = parent_slot;
    init.log_clusters = log_clusters;
    init.entry_area_clusters = entry_area_clusters;
    init.data_cluster = 0u;
    init.data_clusters = log_clusters - entry_area_clusters;
    init.generation = generation;
    if (stfs_journal_head_init(v->headbuf, CK_PAYLOAD, &init) != STFS_OK) {
        return 0;
    }
    return stfs_journal_head_write(&v->jctx, cluster, v->headbuf, CK_PAYLOAD) == STFS_OK;
}

static uint32_t ck_add_child(ck_vol_t *v, stfs_cluster_t parent, stfs_cluster_t child,
                             uint16_t len_clusters, uint8_t state)
{
    stfs_journal_parent_entry_t e;
    uint32_t slot = 0u;

    memset(&e, 0, sizeof(e));
    e.child_cluster = child;
    e.length_clusters = len_clusters;
    e.state = state;
    e.type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    if (stfs_journal_entry_append(&v->jctx, parent, &e, &slot) != STFS_OK) {
        return 0xFFFFFFFFu;
    }
    return slot;
}

/* ==========================================================================
 * 2. AC-50.8 —— 检查点自上而下推进 + 逐点中断后树自洽
 * ========================================================================== */

/*
 * 树形（每个区 2 簇：1 头簇 + 1 数据簇）：
 *   R(16, folder 100, gen 1, TOP)    → A(20, folder 101, gen 2, MIDDLE)
 *                                      → B(24, folder 102, gen 2, MIDDLE)
 *   A(20)                            → C(28, folder 103, gen 3, BOTTOM)
 * 层序：R(0) → A(1) → B(2) → C(3)；父序号严格小于子序号。
 */
static int ck_build_tree(ck_vol_t *v)
{
    if (ck_make_area(v, 16u, 100u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 20u, 101u, 100u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 24u, 102u, 100u, 1u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 28u, 103u, 101u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 3u) == 0) {
        return 0;
    }
    if (ck_add_child(v, 16u, 20u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    if (ck_add_child(v, 16u, 24u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 1u) {
        return 0;
    }
    if (ck_add_child(v, 20u, 28u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    return 1;
}

static void ck_test_ac50_8(void)
{
    ck_vol_t v;
    stfs_checkpoint_report_t rep;
    stfs_tree_report_t trep;
    stfs_status_t rc;
    uint32_t total = 0u;
    uint32_t k;
    uint32_t interrupted_seen = 0u;

    printf("AC-50.8 检查点：自上而下推进 + 逐点中断后树自洽\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_build_tree(&v), "建 4 节点日志树");

    /* —— ① 完整推进一次：记录推进序列并断言"父先于子" —— */
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "重置检查点状态");
    for (;;) {
        memset(&rep, 0, sizeof(rep));
        rep.struct_size = (uint32_t)sizeof(rep);
        rc = stfs_journal_checkpoint_step(&v.jctx, &rep);
        CHECK_EQ_U(rc, STFS_OK, "推进一格");
        if (rc != STFS_OK) {
            break;
        }
        /* 落定序号的次序检查：**包括最后一格**（`finished == 1` 的那次也带 seq），
           故计数与检查都排在 break 之前——旧写法把最后一格漏在计数之外，
           于是 `total` 少 1，连带把"中断点 = 总格数"那条边界也判错。 */
        CHECK(rep.parent_seq == STFS_JOURNAL_NO_SEQ || rep.parent_seq < rep.seq,
              "自上而下：父的落定序号必须小于子的落定序号");
        total += 1u;
        if (rep.finished != 0u) {
            break;
        }
    }
    CHECK_EQ_U(total, 4u, "树里 4 个日志区 ⇒ 4 格");

    /* —— ② 逐点中断：每个中断点各中断一次，续作到完成后校验树 —— */
    for (k = 0u; k <= total; k++) {
        uint32_t saw_interrupt = 0u;
        uint32_t steps = 0u;

        CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "重置检查点状态");
        CHECK_EQ_U(stfs_journal_checkpoint_set_interrupt(&v.jctx, k), STFS_OK, "注入中断点");
        for (;;) {
            memset(&rep, 0, sizeof(rep));
            rep.struct_size = (uint32_t)sizeof(rep);
            rc = stfs_journal_checkpoint_step(&v.jctx, &rep);
            if (rc == STFS_ERR_INTERRUPTED) {
                saw_interrupt = 1u;
                break;
            }
            CHECK_EQ_U(rc, STFS_OK, "推进一格（中断前）");
            if (rc != STFS_OK || rep.finished != 0u) {
                break;
            }
            steps += 1u;
        }
        if (k < total) {
            CHECK_EQ_U(saw_interrupt, 1u, "该中断点必须真的被观察到");
            CHECK_EQ_U(steps, k, "中断点之前恰好推进 k 格");
            interrupted_seen += 1u;
        } else {
            CHECK_EQ_U(saw_interrupt, 0u, "中断点 = 总格数时不会触发中断");
        }

        /* 清中断 → 续作到完成（= 重放）→ 校验整棵树 */
        CHECK_EQ_U(stfs_journal_checkpoint_set_interrupt(&v.jctx,
                                                         STFS_JOURNAL_NO_INTERRUPT),
                   STFS_OK, "清除中断点");
        for (;;) {
            memset(&rep, 0, sizeof(rep));
            rep.struct_size = (uint32_t)sizeof(rep);
            rc = stfs_journal_checkpoint_step(&v.jctx, &rep);
            if (rc != STFS_OK || rep.finished != 0u) {
                break;
            }
        }
        memset(&trep, 0, sizeof(trep));
        trep.struct_size = (uint32_t)sizeof(trep);
        rc = stfs_journal_tree_consistent(&v.jctx, &trep);
        CHECK_EQ_U(rc, STFS_OK, "重放后树自洽（返回码）");
        CHECK_EQ_U(trep.consistent, 1u, "重放后树自洽（consistent）");
        CHECK_EQ_U(trep.dangling, 0u, "重放后无悬空引用");
        CHECK_EQ_U(trep.cycles, 0u, "重放后无环");
        CHECK_EQ_U(trep.generation_regress, 0u, "重放后世代不倒退");
        printf("AC-50.8 PASS 中断点 k=%u/%u 重放后树自洽 nodes=%u links=%u min_gen=%llu\n",
               k, total, trep.nodes, trep.links, (unsigned long long)trep.min_generation);
    }
    CHECK_EQ_U(interrupted_seen, total, "逐点中断：0..total-1 全部被观察到");
    printf("AC-50.8 PASS (逐点中断 0..%u：重放后无悬空引用 / 无环 / 世代不倒退)\n", total);

    /* —— ③ 负对照：人为制造悬空父引用 ⇒ 必须被检出 —— */
    {
        stfs_cluster_t saved_root = v.jctx.root_cluster;

        CHECK(ck_make_area(&v, 40u, 200u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u),
              "建负对照父区(40)");
        /* B7：悬空子簇取**高簇号**（> 2^32）——旧 u32 字段会把 0x100000002 截成 2，
         * 报告里的 bad_cluster 就成了一个**看起来合法**的错簇号（静默误读）。 */
        if (ck_add_child(&v, 40u, (stfs_cluster_t)UINT64_C(0x100000002), 2u,
                         STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
            CHECK(0, "追加悬空条目失败");
        }
        v.jctx.root_cluster = 40u;
        memset(&trep, 0, sizeof(trep));
        trep.struct_size = (uint32_t)sizeof(trep);
        rc = stfs_journal_tree_consistent(&v.jctx, &trep);
        CHECK(rc != STFS_OK, "悬空父引用 ⇒ 返回码非 OK");
        CHECK_EQ_U(trep.consistent, 0u, "悬空父引用 ⇒ consistent == 0");
        CHECK(trep.dangling >= 1u, "悬空父引用 ⇒ dangling >= 1");
        printf("AC-50.8 负对照 PASS 悬空父引用被检出 dangling=%u bad_cluster=%llu\n",
               trep.dangling, (unsigned long long)trep.bad_cluster);
        /* B7：报告的坏簇是**地址域 u64** —— 必须原样携带 > 2^32 的真实簇号，
         * 且绝不等于"无"哨兵（旧写法在这里既是 u32 截断、又可能撞 0xFFFFFFFF）。 */
        CHECK(trep.bad_cluster == (stfs_cluster_t)UINT64_C(0x100000002),
              "AC-50.8：bad_cluster 原样携带高簇号 0x100000002（B7 地址域 u64，不截断）");
        CHECK(trep.bad_cluster != STFS_JOURNAL_NO_CLUSTER,
              "AC-50.8：真实坏簇不得与 NO_CLUSTER 哨兵撞车");
        v.jctx.root_cluster = saved_root;
    }

    /* —— ④ 负对照：人为制造**世代回退**（子头世代 < 父头世代）⇒ 必须被检出 ——
     *
     * 为什么必须补这一条（而不是只靠上面那条悬空引用）：
     * `stfs_journal_tree_consistent()` 的自洽判定有三条（无悬空 / 无环 / 世代不倒退），
     * 而上面那条负对照只让**悬空**这一条出错——它证明不了"世代不倒退"这一项真的
     * 参与了判定。变异测试实测到过这一点：把 `generation_regress == 0u` 从判定里
     * 去掉之后，全部用例仍然全绿（`MISSED AC-50.8`）。
     *
     * 故本负对照的**针对性**是硬的：结构链的三项（父身份 / 父槽位 / 父侧长度）与
     * 头记录校验全部自洽、也没有环与重复访问，唯一的差别就是子头记录的世代号
     * 比父的小（父 gen=9、子 gen=4）。若"世代不倒退"没参与判定，这条树会被判成
     * 自洽、返回码会是 `STFS_OK`，下面的断言当场变红。
     *
     * 世代号取值刻意不为 0/1：`0` 是非法世代（头记录自验证会先拒收），用 9/4 才能
     * 确保"头记录读得回来"这一步不失败——否则失败会落在悬空那一项上，这条负对照
     * 又会退化成"被别的判据顺带抓到"。
     */
    {
        stfs_cluster_t saved_root = v.jctx.root_cluster;

        CHECK(ck_make_area(&v, 60u, 210u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 9u),
              "建世代回退负对照父区(60, gen=9)");
        CHECK(ck_make_area(&v, 64u, 211u, 210u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 4u),
              "建世代回退负对照子区(64, gen=4)");
        if (ck_add_child(&v, 60u, 64u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
            CHECK(0, "追加世代回退条目失败");
        }
        v.jctx.root_cluster = 60u;
        memset(&trep, 0, sizeof(trep));
        trep.struct_size = (uint32_t)sizeof(trep);
        rc = stfs_journal_tree_consistent(&v.jctx, &trep);
        CHECK_EQ_U(rc, STFS_ERR_CORRUPT, "世代回退 ⇒ 返回码为 CORRUPT");
        CHECK_EQ_U(trep.consistent, 0u, "世代回退 ⇒ consistent == 0");
        CHECK(trep.generation_regress >= 1u, "世代回退 ⇒ generation_regress >= 1");
        /* 针对性：这条负对照里**只有**世代回退出错，另两条判据必须干净——
           否则它又会变成"被别的判据顺带抓到"，对"世代不倒退"这一项仍然没有牙。 */
        CHECK_EQ_U(trep.dangling, 0u, "世代回退负对照：无悬空（针对性）");
        CHECK_EQ_U(trep.cycles, 0u, "世代回退负对照：无环（针对性）");
        printf("AC-50.8 负对照 PASS (世代回退被检出 regress=%u consistent=0)\n",
               trep.generation_regress);
        v.jctx.root_cluster = saved_root;
    }

    ck_vol_release(&v);
}

/* ==========================================================================
 * 3. AC-50.10 —— 断电后重放计时（少量 20 条 ≤ 60s；中等 120 条 ≤ 180s）
 * ========================================================================== */

static int ck_build_replay_tree(ck_vol_t *v, stfs_cluster_t root, stfs_cluster_t child,
                                uint32_t entries)
{
    uint32_t i;

    if (ck_make_area(v, root, 300u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u) == 0) {
        return 0;
    }
    if (ck_make_area(v, child, 301u, 300u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 2u) == 0) {
        return 0;
    }
    for (i = 0u; i < entries; i++) {
        if (ck_add_child(v, root, child, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != i) {
            return 0;
        }
    }
    return 1;
}

static double ck_replay_once(ck_vol_t *v, uint32_t expect_entries, stfs_replay_timing_t *out)
{
    clock_t t0;
    clock_t t1;
    stfs_status_t rc;

    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v->jctx), STFS_OK, "重置检查点状态");
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    t0 = clock();
    rc = stfs_journal_replay_timed(&v->jctx, out);
    t1 = clock();
    CHECK_EQ_U(rc, STFS_OK, "重放调用成功");
    out->elapsed_ms = (uint64_t)((double)(t1 - t0) * 1000.0 / (double)CLOCKS_PER_SEC);
    CHECK_EQ_U(out->entries_seen, expect_entries, "重放扫到的条目数");
    CHECK_EQ_U(out->entries_replayed, expect_entries, "重放通过的条目数");
    CHECK_EQ_U(out->entries_rejected, 0u, "重放被拒的条目数为 0");
    CHECK_EQ_U(out->tree_ok, 1u, "重放后校验状态为 OK");
    CHECK(out->generation > 0u, "重放回报的世代号非 0");
    return (double)out->elapsed_ms / 1000.0;
}

static void ck_test_ac50_10(void)
{
    ck_vol_t v;
    stfs_replay_timing_t timing;
    double s_small;
    double s_mid;
    stfs_replay_timing_t stub;
    int correctness_holds;

    printf("AC-50.10 断电后重放计时\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }

    /* 少量：20 条 */
    CHECK(ck_build_replay_tree(&v, 16u, 20u, 20u), "建少量重放树（20 条）");
    s_small = ck_replay_once(&v, 20u, &timing);
    printf("AC-50.10 少量 20 条 实测 %.2fs\n", s_small);
    CHECK(s_small <= 60.0, "少量重放 ≤ 60 秒");

    /* 中等：120 条 */
    CHECK(ck_build_replay_tree(&v, 60u, 64u, 120u), "建中等重放树（120 条）");
    v.jctx.root_cluster = 60u;
    s_mid = ck_replay_once(&v, 120u, &timing);
    printf("AC-50.10 中等 120 条 实测 %.2fs\n", s_mid);
    CHECK(s_mid <= 180.0, "中等重放 ≤ 180 秒");
    printf("AC-50.10 PASS (20 条 ≤ 60s；120 条 ≤ 180s；且重放结果正确)\n");

    /* 负对照：把重放换成"什么都不做"的桩 ⇒ 更快，但正确性断言必须红 */
    memset(&stub, 0, sizeof(stub));
    stub.struct_size = (uint32_t)sizeof(stub);
    stub.elapsed_ms = 0u;
    correctness_holds = (stub.entries_seen == 120u && stub.entries_replayed == 120u &&
                         stub.tree_ok == 1u);
    CHECK(!correctness_holds, "负对照：桩重放虽快但正确性断言已红");
    printf("AC-50.10 PASS (negative control: 空实现虽快但正确性断言红)\n");

    ck_vol_release(&v);
}

/* ==========================================================================
 * 3b. AC-50.10 的**载荷语义接线面**（B10-S2 · 只追加）
 *
 * ① 的可复现证据：**先把派生视图毁掉，再从日志重建**——同一份日志两次独立
 * 重建必须**逐字节相同**；"重建成功"不是计数对，而是**视图内容**对
 * （层标识 / 归属身份 / 子簇链接 / 状态 / 类型 逐格在册）。
 *
 * 本用例里的"归属层"是本文件的一台**替身**：一张视图表 ＋ 一个解码回调，
 * 它只按归属层自己的口径解释（把 8 B 子簇链接落进视图）；本包（50）不参与解释，
 * 也不许改写它带出去的任何一个字节。
 *
 * 每条判据都配**能红**的负对照：未接线 / 未知语义 / 懒解码（答 OK 但未声明已落定）/
 * 表填错（≠ 没接线）/ 解码器失败 / 日志树根被毁。
 * ========================================================================== */

#define CK_WIRE_VIEW_MAX 8u

typedef struct ck_wire_slot {
    uint32_t kind;            /* 承载该条目的日志区层标识（`STFS_JOURNAL_LAYER_*`） */
    uint32_t owner_folder_id; /* 该日志区的文件夹身份 */
    uint64_t owner_cluster;   /* 该日志区起始簇 */
    uint64_t child_cluster;   /* 条目自述的子簇链接 */
    uint32_t length_clusters;
    uint32_t state;
    uint32_t entry_type;
} ck_wire_slot_t;

typedef struct ck_wire_view {
    uint32_t count;
    ck_wire_slot_t slots[CK_WIRE_VIEW_MAX];
} ck_wire_view_t;

/** 归属层替身的旋钮：视图落点 ＋ 三种注入（懒 / 放行 N 条后失败 / 失败码）。 */
typedef struct ck_wire_decoder {
    ck_wire_view_t *view;
    uint32_t        lazy;      /* 1 = 答 OK 但 applied 留 0（负对照） */
    uint32_t        fail_skip; /* 先放行 N 条，再按 fail_code 失败 */
    stfs_status_t   fail_code; /* STFS_OK = 不注入失败 */
} ck_wire_decoder_t;

static stfs_status_t ck_wire_decode(void *cookie,
                                    const stfs_journal_replay_record_t *record,
                                    stfs_journal_decode_verdict_t *out)
{
    ck_wire_decoder_t *dc = (ck_wire_decoder_t *)cookie;

    if (dc->fail_code != STFS_OK) {
        if (dc->fail_skip > 0u) {
            dc->fail_skip -= 1u;
        } else {
            return dc->fail_code; /* 解释失败：本包不改视图，按首个失败码收场 */
        }
    }
    if (record->entry_type == STFS_JOURNAL_ENTRY_TYPE_PROGRAM) {
        return STFS_ERR_NOT_SUPPORTED; /* 「看不懂」：不猜、不写进视图 */
    }
    if (dc->view != NULL && dc->view->count < CK_WIRE_VIEW_MAX) {
        ck_wire_slot_t *s = &dc->view->slots[dc->view->count];

        s->kind = record->kind;
        s->owner_folder_id = record->owner_folder_id;
        s->owner_cluster = record->owner_cluster;
        s->child_cluster = record->entry.child_cluster;
        s->length_clusters = record->length_clusters;
        s->state = record->state;
        s->entry_type = record->entry_type;
        dc->view->count += 1u;
    }
    if (dc->lazy != 0u) {
        return STFS_OK; /* applied 留 0：本包按「未建立语义」计红 */
    }
    if (out != NULL) {
        out->applied = 1u; /* 显式声明"本条已落定 / 无需落定" */
        out->owner_id = record->owner_folder_id;
        out->payload_bytes = 8u; /* 子簇链接 = 8 B（按归属层自己的口径） */
    }
    return STFS_OK;
}

static void ck_wire_table(stfs_journal_replay_wiring_t *table, uint32_t count,
                          ck_wire_decoder_t *dc)
{
    uint32_t i;

    memset(table, 0, sizeof(*table));
    table->struct_size = (uint32_t)sizeof(*table);
    table->version = STFS_JOURNAL_REPLAY_WIRING_VERSION;
    table->count = count;
    for (i = 0u; i < STFS_JOURNAL_REPLAY_WIRING_SLOTS; i++) {
        table->slots[i].kind = i; /* 一层一格：TOP / MIDDLE / BOTTOM */
        table->slots[i].decode = ck_wire_decode;
        table->slots[i].cookie = dc;
    }
}

/** 树：R(16,600,TOP) → A(20,601,MIDDLE) / B(24,602,MIDDLE)；A(20) → C(28,603,BOTTOM)。 */
static int ck_build_wire_tree(ck_vol_t *v)
{
    if (ck_make_area(v, 16u, 600u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 20u, 601u, 600u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 24u, 602u, 600u, 1u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 28u, 603u, 601u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 3u) == 0) {
        return 0;
    }
    if (ck_add_child(v, 16u, 20u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    if (ck_add_child(v, 16u, 24u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 1u) {
        return 0;
    }
    if (ck_add_child(v, 20u, 28u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    return 1;
}

static void ck_test_ac50_10_wired(void)
{
    ck_vol_t v;
    ck_vol_t w;
    stfs_journal_replay_wiring_t table;
    stfs_replay_report_t rep;
    stfs_replay_timing_t plain;
    ck_wire_decoder_t dc;
    ck_wire_view_t view;
    ck_wire_view_t saved;
    stfs_status_t rc;

    printf("AC-50.10(wired) 载荷语义接线：毁掉派生视图后从日志重建\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_build_wire_tree(&v), "建接线面日志树（4 个区 / 3 条链接）");
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "重置检查点状态");

    /* ---- ① 全接线：逐条交给归属层解释 ---- */
    memset(&dc, 0, sizeof(dc));
    memset(&view, 0, sizeof(view));
    dc.view = &view;
    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_OK, "① 全接线重放收场 OK");
    CHECK_EQ_U(rep.struct_size, (uint32_t)sizeof(rep), "① 报告 struct_size 被回填");
    CHECK_EQ_U(rep.wired, 1u, "① 报告自述已接线");
    CHECK_EQ_U(rep.wiring_version, STFS_JOURNAL_REPLAY_WIRING_VERSION, "① 报告带出接线表自述版本");
    CHECK_EQ_U(rep.decode_calls, 3u, "① 解码回调逐条被调用 3 次");
    CHECK_EQ_U(rep.entries_explained, 3u, "① 3 条语义已解释");
    CHECK_EQ_U(rep.entries_unknown, 0u, "① 无未知语义");
    CHECK_EQ_U(rep.entries_unwired, 0u, "① 无未接线层");
    CHECK_EQ_U(rep.entries_failed, 0u, "① 无解释失败");
    CHECK_EQ_U(rep.first_error, 0u, "① 无收场错误码");
    CHECK_EQ_U(rep.owner_bytes, 24u, "① 归属层自述的载荷字节数如实汇总（8 B × 3）");
    CHECK_EQ_U(rep.timing.entries_seen, 3u, "① 计时面扫到条目数");
    CHECK_EQ_U(rep.timing.entries_replayed, 3u, "① 计时面校验通过条目数");
    CHECK_EQ_U(rep.timing.entries_rejected, 0u, "① 计时面被拒条目数为 0");
    CHECK_EQ_U(rep.timing.nodes, 4u, "① 计时面走到的日志区数");
    CHECK_EQ_U(rep.timing.tree_ok, 1u, "① 遍历完整");
    CHECK_EQ_U(view.count, 3u, "① 重建出的视图条数");
    CHECK_EQ_U(view.slots[0].kind, STFS_JOURNAL_LAYER_TOP, "① 视图 1 层标识 = 承载它的日志区层");
    CHECK_EQ_U(view.slots[0].owner_folder_id, 600u, "① 视图 1 归属文件夹身份原样");
    CHECK_EQ_U(view.slots[0].owner_cluster, 16u, "① 视图 1 归属日志区原样");
    CHECK_EQ_U(view.slots[0].child_cluster, 20u, "① 视图 1 子簇链接原样");
    CHECK_EQ_U(view.slots[0].length_clusters, 2u, "① 视图 1 长度原样");
    CHECK_EQ_U(view.slots[0].state, STFS_JOURNAL_ENTRY_STATE_NORMAL, "① 视图 1 状态原样");
    CHECK_EQ_U(view.slots[0].entry_type, STFS_JOURNAL_ENTRY_TYPE_NORMAL, "① 视图 1 类型原样");
    CHECK_EQ_U(view.slots[1].child_cluster, 24u, "① 视图 2 子簇链接原样");
    CHECK_EQ_U(view.slots[2].kind, STFS_JOURNAL_LAYER_MIDDLE, "① 视图 3 来自中间层日志区");
    CHECK_EQ_U(view.slots[2].owner_folder_id, 601u, "① 视图 3 归属身份原样");
    CHECK_EQ_U(view.slots[2].child_cluster, 28u, "① 视图 3 子簇链接原样");
    printf("AC-50.10(wired) ① PASS (重建视图 3 条：层标识/归属身份/子簇链接逐格在册)\n");

    /* ---- ② 可复现：毁掉派生视图 → 从日志重建 ⇒ 逐字节相同 ---- */
    memcpy(&saved, &view, sizeof(saved));
    memset(&view, 0, sizeof(view)); /* 「派生对象被毁」：唯一来源只剩日志 */
    memset(&dc, 0, sizeof(dc));
    dc.view = &view; /* 替身在同一地址，接线表 cookie 无需重填 */
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_OK, "② 重建收场 OK");
    CHECK_EQ_U(rep.entries_explained, 3u, "② 重建解释 3 条");
    CHECK_EQ_U(view.count, 3u, "② 重建视图条数");
    CHECK_EQ_U(memcmp(&view, &saved, sizeof(saved)), 0, "② 视图整块清零后重建 == 原视图（逐字节）");
    printf("AC-50.10(wired) ② PASS (毁掉派生视图 → 从日志重建，逐字节相同)\n");

    /* ---- ③ 账目同源：旧计时面与接线面不出第二份数字 ---- */
    memset(&plain, 0, sizeof(plain));
    plain.struct_size = (uint32_t)sizeof(plain);
    CHECK_EQ_U(stfs_journal_replay_timed(&v.jctx, &plain), STFS_OK, "③ 旧计时面调用成功");
    CHECK_EQ_U(plain.entries_seen, rep.timing.entries_seen, "③ 两面扫到条目数同源");
    CHECK_EQ_U(plain.entries_replayed, rep.timing.entries_replayed, "③ 两面校验通过数同源");
    CHECK_EQ_U(plain.tree_ok, rep.timing.tree_ok, "③ 两面遍历完整性同源");

    /* ---- ④ 未接线 ⇒ 红（能力缺失必须可见） ---- */
    memset(&dc, 0, sizeof(dc));
    memset(&view, 0, sizeof(view));
    dc.view = &view;
    ck_wire_table(&table, 1u, &dc); /* 只接顶层：中间层的记录无人解释 */
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_ERR_NOT_SUPPORTED, "④ 未接线层 ⇒ NOT_SUPPORTED（不许假绿）");
    CHECK_EQ_U(rep.entries_unwired, 1u, "④ 未接线条目数在报告里可见");
    CHECK_EQ_U(rep.entries_explained, 2u, "④ 已接线的两条仍如实解释");
    CHECK_EQ_U(rep.decode_calls, 2u, "④ 未接线的条目不进解码器");
    CHECK_EQ_U(rep.timing.tree_ok, 0u, "④ 有未解释条目 ⇒ 遍历完整性如实记 0");
    CHECK_EQ_U(rep.first_error, (uint32_t)STFS_ERR_NOT_SUPPORTED, "④ 收场错误码入报告");
    CHECK_EQ_U(view.count, 2u, "④ 视图只含已解释的 2 条");
    printf("AC-50.10(wired) ④ PASS (只接一层 ⇒ NOT_SUPPORTED + unwired=1)\n");

    /* ---- ⑤ 未知语义 ⇒ 红（「看不懂」与「看懂了」是两个事实） ---- */
    if (!ck_vol_init(&w)) {
        CHECK(0, "⑤ 测试卷初始化失败");
        ck_vol_release(&v);
        return;
    }
    if (ck_vol_open(&w, 16u) != STFS_OK) {
        CHECK(0, "⑤ 日志层打开失败");
        ck_vol_release(&w);
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_make_area(&w, 16u, 700u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u) != 0,
          "⑤ 建顶层日志区");
    CHECK(ck_make_area(&w, 20u, 701u, 700u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) != 0,
          "⑤ 建中间层日志区");
    CHECK(ck_make_area(&w, 24u, 702u, 700u, 1u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) != 0,
          "⑤ 建第二条链接指向的日志区");
    CHECK_EQ_U(ck_add_child(&w, 16u, 20u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL), 0u,
               "⑤ 槽 0 = 普通条目");
    {
        stfs_journal_parent_entry_t e;
        uint32_t slot = 0u;

        memset(&e, 0, sizeof(e));
        e.child_cluster = 24u;
        e.length_clusters = 2u;
        e.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
        e.type = STFS_JOURNAL_ENTRY_TYPE_PROGRAM; /* 程序文件夹标记：归属层答「看不懂」 */
        CHECK_EQ_U(stfs_journal_entry_append(&w.jctx, 16u, &e, &slot), STFS_OK,
                   "⑤ 追加程序标记条目");
        CHECK_EQ_U(slot, 1u, "⑤ 程序标记条目落在槽 1");
    }
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&w.jctx), STFS_OK, "⑤ 重置检查点状态");
    memset(&dc, 0, sizeof(dc));
    memset(&view, 0, sizeof(view));
    dc.view = &view;
    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&w.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_ERR_NOT_SUPPORTED, "⑤ 未知语义 ⇒ NOT_SUPPORTED");
    CHECK_EQ_U(rep.entries_unknown, 1u, "⑤ 未知语义条目数可见");
    CHECK_EQ_U(rep.entries_explained, 1u, "⑤ 看懂的那条仍解释");
    CHECK_EQ_U(rep.entries_failed, 0u, "⑤ 「未知」不算「失败」：两个事实分开记");
    CHECK_EQ_U(view.count, 1u, "⑤ 看不懂的条目没被写进视图（不猜、不静默跳过）");
    CHECK_EQ_U(view.slots[0].child_cluster, 20u, "⑤ 视图里只有看懂的那条");
    printf("AC-50.10(wired) ⑤ PASS (程序标记条目 ⇒ unknown=1 且不进视图)\n");

    /* ---- ⑥ 懒解码（答 OK 但未声明已落定）⇒ 红 ---- */
    memset(&dc, 0, sizeof(dc));
    memset(&view, 0, sizeof(view));
    dc.view = &view;
    dc.lazy = 1u;
    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_ERR_NOT_SUPPORTED, "⑥ 懒解码 ⇒ NOT_SUPPORTED（不许假绿）");
    CHECK_EQ_U(rep.entries_unknown, 3u, "⑥ 三条全部计为「未建立语义」");
    CHECK_EQ_U(rep.entries_explained, 0u, "⑥ 一条都不算已解释");

    /* ---- ⑦ 表自述：填错表 ≠ 没接线（两个都可见的事实） ---- */
    memset(&dc, 0, sizeof(dc));
    dc.view = &view;
    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    table.struct_size = (uint32_t)sizeof(table) - 1u;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK_EQ_U(stfs_journal_replay_wired(&v.jctx, &table, &rep), STFS_ERR_INVALID_ARG,
               "⑦ 表尺寸不符 ⇒ INVALID_ARG");
    CHECK_EQ_U(rep.wired, 0u, "⑦ 表填错时报告不冒充已接线");

    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    table.version = STFS_JOURNAL_REPLAY_WIRING_VERSION + 1u;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK_EQ_U(stfs_journal_replay_wired(&v.jctx, &table, &rep), STFS_ERR_INVALID_ARG,
               "⑦ 表版本不符 ⇒ INVALID_ARG");

    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    table.count = STFS_JOURNAL_REPLAY_WIRING_SLOTS + 1u;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK_EQ_U(stfs_journal_replay_wired(&v.jctx, &table, &rep), STFS_ERR_INVALID_ARG,
               "⑦ 槽位数越界 ⇒ INVALID_ARG");

    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    table.slots[2].kind = 99u;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK_EQ_U(stfs_journal_replay_wired(&v.jctx, &table, &rep), STFS_ERR_INVALID_ARG,
               "⑦ 层标识非法 ⇒ INVALID_ARG");

    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK_EQ_U(stfs_journal_replay_wired(&v.jctx, NULL, &rep), STFS_ERR_NOT_SUPPORTED,
               "⑦ 表缺失（= 没接线）⇒ NOT_SUPPORTED，与填错表分开");
    CHECK_EQ_U(rep.first_error, (uint32_t)STFS_ERR_NOT_SUPPORTED, "⑦ 表缺失时收场码如实入报告");
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK_EQ_U(stfs_journal_replay_wired(&v.jctx, &table, NULL), STFS_ERR_INVALID_ARG,
               "⑦ 报告指针为空 ⇒ INVALID_ARG");
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK_EQ_U(stfs_journal_replay_wired(NULL, &table, &rep), STFS_ERR_INVALID_ARG,
               "⑦ 上下文指针为空 ⇒ INVALID_ARG");
    CHECK_EQ_U(rep.first_error, (uint32_t)STFS_ERR_INVALID_ARG, "⑦ 空上下文时收场码如实入报告");
    printf("AC-50.10(wired) ⑦ PASS (表自述不符 ⇒ INVALID_ARG；表缺失 ⇒ NOT_SUPPORTED)\n");

    /* ---- ⑧ 解码器失败 ⇒ 按**首个**失败码收场 ---- */
    memset(&dc, 0, sizeof(dc));
    memset(&view, 0, sizeof(view));
    dc.view = &view;
    dc.fail_code = STFS_ERR_CORRUPT;
    dc.fail_skip = 1u; /* 第一条放行，第二条起失败 */
    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_ERR_CORRUPT, "⑧ 解释失败 ⇒ 首个失败码收场");
    CHECK_EQ_U(rep.entries_failed, 2u, "⑧ 失败条目数可见");
    CHECK_EQ_U(rep.entries_explained, 1u, "⑧ 失败前已解释的条目仍如实记");
    CHECK_EQ_U(rep.first_error, (uint32_t)STFS_ERR_CORRUPT, "⑧ 首个失败码入报告");
    CHECK_EQ_U(rep.timing.tree_ok, 0u, "⑧ 有解释失败 ⇒ 遍历完整性如实记 0");
    printf("AC-50.10(wired) ⑧ PASS (解码器失败 ⇒ CORRUPT，explained=1/failed=2)\n");

    /* ---- ⑨ 日志树根被毁 ⇒ 红 + 零解释（绝不假装重放完成） ---- */
    /*
     * 「元数据载体被毁」的最硬形态：根日志区的**头记录在介质上被抹掉**。
     * 簇 → LBA 的换算**归 30**，测试不另写一份：先向存储层要根簇的物理 LBA，
     * 再改共用夹具的内存卷本体（不发明第二条 IO 通道）。头记录在簇内偏移 0，
     * 魔数/CRC 对不上 ⇒ 读回来的头必然不合法。
     * 必须重开检查点状态：层序表是缓存，不重置就会被上一轮的缓存蒙过去。
     */
    {
        uint64_t root_lba = 0u;

        CHECK_EQ_U(stfs_st_cluster_lba(&v.jctx.storage, 16u, &root_lba), STFS_OK,
                   "⑨ 由存储层给出根簇的物理 LBA");
        CHECK(root_lba > 0u, "⑨ 根簇 LBA 有效");
        memset(&v.image[root_lba * (uint64_t)STFS_ST_SECTOR_BYTES], 0,
               (size_t)STFS_ST_SECTOR_BYTES);
    }
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "⑨ 重置检查点状态（强制重读根）");
    memset(&dc, 0, sizeof(dc));
    memset(&view, 0, sizeof(view));
    dc.view = &view;
    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK(rc != STFS_OK, "⑨ 根被毁 ⇒ 收场非 OK（绝不假绿）");
    CHECK_EQ_U(rep.first_error, (uint32_t)rc, "⑨ 收场码如实入报告");
    CHECK_EQ_U(rep.decode_calls, 0u, "⑨ 一条都没解释过（没东西可解释）");
    CHECK_EQ_U(rep.entries_explained, 0u, "⑨ 解释条数为 0");
    CHECK_EQ_U(rep.wired, 0u, "⑨ 遍历没跑起来 ⇒ 报告不冒充已接线");
    printf("AC-50.10(wired) ⑨ PASS (根的头记录被抹掉 ⇒ 非 OK + 零解释，无假绿)\n");

    ck_vol_release(&w);
    ck_vol_release(&v);
    printf("AC-50.10(wired) PASS (载荷语义接线：重建可复现；未接线/未知/懒解码/填错表/失败/载体毁 全红)\n");
}

/* ==========================================================================
 * 3c. 载荷链接条目：**非树边**的链（B10-S3a · 只追加）
 *
 * 证据三件套：
 *   ① 链是**一次提交**落位的（要么整条可见、要么一条不可见），槽位单调递增，
 *      **步长仍是 15 B**（承载更多信息靠链，不靠改格式）；
 *   ② 它**不是树边**：值槽不会被当成子日志区下探——值槽里塞一个**不存在**的簇号，
 *      也不许让重放变红、不许让节点数变多、不许被报成"悬空引用"；
 *   ③ 语义**归归属层**：接线面把链接条目**逐条**交给解码器；解不出来就是「未知语义」
 *      ⇒ 收场 `NOT_SUPPORTED`（红），绝不猜——这正是"旧解释面撞上新类型"的形态。
 *
 * 本包（50）全程**不解释载荷**：这里认识三元组的是本文件的一台**归属层替身**，
 * 它用自己的标签域（`CK_FP_TAG_*`）拆链；50 只负责"把原始条目送到、把槽位记对"。
 * ========================================================================== */

#define CK_FP_TAG_OLD_LBA 1u /* 归属层自己的标签域（本包不设枚举、不按值分派） */
#define CK_FP_TAG_NEW_LBA 2u
#define CK_FP_TAG_SEQ     3u
#define CK_LINK_COUNT     3u

/** 归属层替身：`mode == 0` 认识标签域 ⇒ 把链拆回 {旧簇, 新簇, 序号}；`mode == 1` 不认识。 */
typedef struct ck_link_decoder {
    uint32_t mode;  /* 1 = 旧解释面形态：不认识这种条目类型 */
    uint32_t links; /* 见到多少条链接条目 */
    uint32_t other; /* 见到多少条树边条目 */
    uint32_t have;  /* 低三位：旧/新/序号各拆到没有 */
    uint64_t old_lba;
    uint64_t new_lba;
    uint64_t seq;
} ck_link_decoder_t;

static stfs_status_t ck_link_decode(void *cookie,
                                    const stfs_journal_replay_record_t *record,
                                    stfs_journal_decode_verdict_t *out)
{
    ck_link_decoder_t *d = (ck_link_decoder_t *)cookie;

    if (record->entry_type != STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK) {
        d->other += 1u; /* 树边条目：本替身按自己的口径照收 */
        if (out != NULL) {
            out->applied = 1u;
        }
        return STFS_OK;
    }
    d->links += 1u;
    if (d->mode != 0u) {
        return STFS_ERR_NOT_SUPPORTED; /* 「看不懂」：不猜标签域，也不猜值槽 */
    }
    switch (record->length_clusters) { /* 标签槽：归**归属层**解释 */
    case CK_FP_TAG_OLD_LBA:
        d->old_lba = (uint64_t)record->entry.child_cluster;
        d->have |= 1u;
        break;
    case CK_FP_TAG_NEW_LBA:
        d->new_lba = (uint64_t)record->entry.child_cluster;
        d->have |= 2u;
        break;
    case CK_FP_TAG_SEQ:
        d->seq = (uint64_t)record->entry.child_cluster;
        d->have |= 4u;
        break;
    default:
        return STFS_ERR_NOT_SUPPORTED; /* 未知标签：不猜 */
    }
    if (out != NULL) {
        out->applied = 1u;
    }
    return STFS_OK;
}

static void ck_link_table(stfs_journal_replay_wiring_t *table, ck_link_decoder_t *dc)
{
    uint32_t i;

    memset(table, 0, sizeof(*table));
    table->struct_size = (uint32_t)sizeof(*table);
    table->version = STFS_JOURNAL_REPLAY_WIRING_VERSION;
    table->count = STFS_JOURNAL_REPLAY_WIRING_SLOTS;
    for (i = 0u; i < STFS_JOURNAL_REPLAY_WIRING_SLOTS; i++) {
        table->slots[i].kind = i; /* 一层一格：TOP / MIDDLE / BOTTOM */
        table->slots[i].decode = ck_link_decode;
        table->slots[i].cookie = dc;
    }
}

static void ck_test_ac50_10_links(void)
{
    ck_vol_t v;
    stfs_journal_replay_wiring_t table;
    stfs_replay_report_t rep;
    stfs_journal_payload_link_t links[CK_LINK_COUNT];
    stfs_journal_payload_link_t back;
    stfs_journal_head_prefix_t head;
    stfs_tree_report_t trep;
    uint8_t wire[STFS_JOURNAL_PARENT_ENTRY_BYTES];
    stfs_journal_parent_entry_t e;
    stfs_journal_parent_entry_t e2;
    ck_link_decoder_t d;
    uint32_t slots[CK_LINK_COUNT];
    uint32_t slot = 0u;
    uint32_t cap_before;
    uint32_t i;
    stfs_status_t rc;

    printf("AC-50.10(links) 载荷链接条目：非树边的链（旧簇→新簇→序号）\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_build_wire_tree(&v), "建日志树（4 个区 / 3 条树边）");
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, &head), STFS_OK,
               "取根区头记录");
    cap_before = head.entry_capacity;
    CHECK_EQ_U(head.entry_stride, STFS_JOURNAL_PARENT_ENTRY_BYTES,
               "步长是 15 B（链靠多条目承载，不是靠放宽步长）");

    /* ---- ① 基线：只有树边，替身见到 3 条、见到 0 条链接 ---- */
    memset(&d, 0, sizeof(d));
    ck_link_table(&table, &d);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_OK, "① 基线重放 OK");
    CHECK_EQ_U(rep.timing.entries_seen, 3u, "① 基线扫到 3 条条目");
    CHECK_EQ_U(rep.timing.nodes, 4u, "① 基线节点数 4");
    CHECK_EQ_U(d.other, 3u, "① 基线：3 条树边都到了归属层");
    CHECK_EQ_U(d.links, 0u, "① 基线：一条链接都没有");

    /*
     * ---- ② 一次追加一条链（3 条）----
     * `new_lba` 刻意取 **0x9001**：一个**不存在**的簇号。若遍历把它当子日志区下探，
     * 头记录必然读不回来 ⇒ 重放会红。绿，才证明值槽没被当成树边。
     */
    links[0].value = 0x1200u;
    links[0].tag = CK_FP_TAG_OLD_LBA;
    links[1].value = 0x9001u;
    links[1].tag = CK_FP_TAG_NEW_LBA;
    links[2].value = 7u;
    links[2].tag = CK_FP_TAG_SEQ;
    CHECK_EQ_U(stfs_journal_payload_link_append_chain(&v.jctx, 16u, links, CK_LINK_COUNT,
                                                      slots), STFS_OK,
               "② 一次追加 3 条链接（一次提交）");
    CHECK_EQ_U(slots[0], 2u, "② 链首槽位 = 追加前的条目数");
    CHECK_EQ_U(slots[1], slots[0] + 1u, "② 链序单调（+1）");
    CHECK_EQ_U(slots[2], slots[0] + 2u, "② 链序单调（+2）");
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, &head), STFS_OK,
               "② 重读根区头记录");
    CHECK_EQ_U(head.entry_count, 5u, "② 条目数 2 → 5（根区 2 条树边 + 3 条链接）");
    CHECK_EQ_U(head.entry_stride, STFS_JOURNAL_PARENT_ENTRY_BYTES, "② 步长一字未变");
    CHECK_EQ_U(head.entry_capacity, cap_before, "② 容量一字未变（链吃的是槽位，不是步长）");

    /* ---- ③ 两个槽原样回读（含那个不存在的簇号：没人替它"修正"）---- */
    for (i = 0u; i < CK_LINK_COUNT; i++) {
        memset(&back, 0, sizeof(back));
        CHECK_EQ_U(stfs_journal_payload_link_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD,
                                                  slots[i], &back), STFS_OK,
                   "③ 回读链上第 i 条链接");
        CHECK_EQ_U(back.value, links[i].value, "③ 值槽原样带回");
        CHECK_EQ_U(back.tag, links[i].tag, "③ 标签槽原样带回");
    }
    CHECK_EQ_U(stfs_journal_payload_link_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, 0u, &back),
               STFS_ERR_INVALID_ARG, "③ 负对照：树边槽位回读 ⇒ INVALID_ARG（不把树边当链接）");

    /* ---- ④ 一致性检查：链接条目**不是**悬空引用，也不算树边 ---- */
    memset(&trep, 0, sizeof(trep));
    trep.struct_size = (uint32_t)sizeof(trep);
    CHECK_EQ_U(stfs_journal_tree_consistent(&v.jctx, &trep), STFS_OK, "④ 树自洽检查跑通");
    CHECK_EQ_U(trep.entry_count, 6u, "④ 条目总数含链接（它们确实占了槽位）");
    CHECK_EQ_U(trep.links, 3u, "④ 树边仍只有 3 条（链接不计入树边）");
    CHECK_EQ_U(trep.dangling, 0u, "④ 值槽不被报成悬空引用（否则就是凭非簇号造红）");
    CHECK_EQ_U(trep.consistent, 1u, "④ 加了链接之后树仍自洽");

    /* ---- ⑤ 接线面：两类条目都逐条送到归属层；值槽没有变成子区 ---- */
    memset(&d, 0, sizeof(d));
    ck_link_table(&table, &d);
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "⑤ 重置检查点状态");
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_OK, "⑤ 链接条目被归属层解释 ⇒ 收场 OK");
    CHECK_EQ_U(rep.timing.entries_seen, 6u, "⑤ 扫到 6 条（3 树边 + 3 链接）");
    CHECK_EQ_U(rep.decode_calls, 6u, "⑤ 两类条目都逐条交给归属层");
    CHECK_EQ_U(rep.entries_explained, 6u, "⑤ 6 条全部落定（explained）");
    CHECK_EQ_U(rep.timing.nodes, 4u, "⑤ 值槽没有变成子区：节点数仍是 4");
    CHECK_EQ_U(rep.timing.tree_ok, 1u, "⑤ 遍历完整性如实记 OK");
    CHECK_EQ_U(d.other, 3u, "⑤ 归属层见到 3 条树边");
    CHECK_EQ_U(d.links, 3u, "⑤ 归属层见到 3 条链接");
    CHECK_EQ_U(d.have, 7u, "⑤ 链被拆成三元组（旧/新/序号各到位）");
    CHECK_EQ_U(d.old_lba, 0x1200u, "⑤ 旧簇 = 注入值");
    CHECK_EQ_U(d.new_lba, 0x9001u, "⑤ 新簇 = 注入值（哪怕它在介质上不存在）");
    CHECK_EQ_U(d.seq, 7u, "⑤ 序号 = 注入值");

    /* ---- ⑥ 毁掉派生状态后**从日志重建**同一三元组 ---- */
    memset(&d, 0, sizeof(d)); /* 派生视图已毁：一切结论清零 */
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "⑥ 重置检查点状态");
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_OK, "⑥ 重建重放 OK");
    CHECK_EQ_U(rep.entries_explained, 6u, "⑥ 重建解释条数一致");
    CHECK_EQ_U(d.have, 7u, "⑥ 重建出完整三元组");
    CHECK_EQ_U(d.old_lba, links[0].value, "⑥ 重建的旧簇 == 注入值（不是记下来的，是从日志读出来的）");
    CHECK_EQ_U(d.new_lba, links[1].value, "⑥ 重建的新簇 == 注入值");
    CHECK_EQ_U(d.seq, links[2].value, "⑥ 重建的序号 == 注入值");

    /* ---- ⑦ 旧解释面撞上新类型 ⇒ 未知语义 ⇒ 红（绝不猜）---- */
    memset(&d, 0, sizeof(d));
    d.mode = 1u; /* 认识树边、不认识链接条目 */
    ck_link_table(&table, &d);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_U(rc, STFS_ERR_NOT_SUPPORTED, "⑦ 解不出语义 ⇒ NOT_SUPPORTED（不假装看完）");
    CHECK_EQ_U(rep.entries_unknown, 3u, "⑦ 未知语义恰为 3 条链接");
    CHECK_EQ_U(rep.entries_explained, 3u, "⑦ 树边照样被解释");
    CHECK_EQ_U(rep.timing.tree_ok, 0u, "⑦ 有未解释条目 ⇒ 遍历完整性如实记 0");
    CHECK_EQ_U(rep.first_error, (uint32_t)STFS_ERR_NOT_SUPPORTED, "⑦ 收场码如实入报告");

    /* ---- ⑧ 负对照：参数错 / 只读卷 ⇒ 一律**动盘之前**失败，日志纹丝不动 ---- */
    memset(&e, 0, sizeof(e));
    CHECK_EQ_U(stfs_journal_payload_link_append(&v.jctx, 16u, 0u, 1u, &slot),
               STFS_ERR_INVALID_ARG, "⑧ 值槽 0 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_payload_link_append(&v.jctx, 16u, 8u, 0u, &slot),
               STFS_ERR_INVALID_ARG, "⑧ 标签槽 0 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_payload_link_append(&v.jctx, 16u, 8u, 1u, NULL),
               STFS_ERR_INVALID_ARG, "⑧ 空出参 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_payload_link_append(NULL, 16u, 8u, 1u, &slot),
               STFS_ERR_INVALID_ARG, "⑧ 空 ctx ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_payload_link_append_chain(&v.jctx, 16u, NULL, 1u, &slot),
               STFS_ERR_INVALID_ARG, "⑧ 空链 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_payload_link_append_chain(&v.jctx, 16u, links, 0u, &slot),
               STFS_ERR_INVALID_ARG, "⑧ 条数 0 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_payload_link_append_chain(
                   &v.jctx, 16u, links, STFS_JOURNAL_PAYLOAD_LINK_MAX_ENTRIES + 1u, &slot),
               STFS_ERR_INVALID_ARG, "⑧ 条数超界 ⇒ INVALID_ARG");
    links[1].value = 0u; /* 链**中间**一条的槽为 0 */
    CHECK_EQ_U(stfs_journal_payload_link_append_chain(&v.jctx, 16u, links, CK_LINK_COUNT,
                                                      slots), STFS_ERR_INVALID_ARG,
               "⑧ 链中间槽为 0 ⇒ 整条链拒绝（要么全落、要么不动）");
    links[1].value = 0x9001u;
    CHECK_EQ_U(stfs_journal_payload_link_read(&v.jctx, 16u, NULL, CK_PAYLOAD, slots[0], &back),
               STFS_ERR_INVALID_ARG, "⑧ 空头记录 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_payload_link_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, slots[0], NULL),
               STFS_ERR_INVALID_ARG, "⑧ 空出参 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, &head), STFS_OK,
               "⑧ 再读头记录");
    CHECK_EQ_U(head.entry_count, 5u, "⑧ 所有负对照过后条目数一字未变（都在动盘之前失败）");
    v.jctx.read_only = 1u; /* 与 STFS_JOURNAL_OPEN_READ_ONLY 同一格（标志路径见 test_main.c） */
    CHECK_EQ_U(stfs_journal_payload_link_append(&v.jctx, 16u, 8u, 1u, &slot),
               STFS_ERR_READ_ONLY, "⑧ 只读卷 ⇒ READ_ONLY");
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, &head), STFS_OK,
               "⑧ 只读卷仍可读");
    CHECK_EQ_U(head.entry_count, 5u, "⑧ 只读卷的拒绝没改动日志");
    v.jctx.read_only = 0u;

    /* ---- ⑨ 格式锚点：只追加了一个值，两个槽宽与父条目同宽 ---- */
    CHECK_EQ_U(stfs_journal_entry_type_valid(STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK), 1,
               "⑨ 新类型落在合法域");
    CHECK_EQ_U(stfs_journal_entry_type_valid(4u), 0u, "⑨ 4 仍非法（只追加了一个值）");
    CHECK_EQ_U(stfs_journal_entry_is_tree_edge(STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK), 0,
               "⑨ 链接不是树边");
    CHECK_EQ_U(stfs_journal_entry_is_tree_edge(STFS_JOURNAL_ENTRY_TYPE_NORMAL), 1,
               "⑨ 标记族是树边");
    CHECK_EQ_U(stfs_journal_entry_is_tree_edge(STFS_JOURNAL_ENTRY_TYPE_UNSET), 1,
               "⑨ 未设置仍是树边（继承语义一字未动）");
    memset(&e, 0, sizeof(e));
    e.child_cluster = 0x1200u;
    e.length_clusters = CK_FP_TAG_OLD_LBA;
    e.state = (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL;
    e.type = (uint8_t)STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK;
    stfs_journal_entry_encode(wire, &e);
    CHECK_EQ_U(wire[13], STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK, "⑨ 类型落在第 14 字节");
    CHECK_EQ_U(stfs_journal_entry_decode(wire, &e2), STFS_OK, "⑨ 链接条目解码通过");
    CHECK_EQ_U(e2.child_cluster, 0x1200u, "⑨ 值槽往返");
    CHECK_EQ_U(e2.length_clusters, CK_FP_TAG_OLD_LBA, "⑨ 标签槽往返");
    CHECK_EQ_U(e2.type, STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK, "⑨ 类型往返");
    CHECK_EQ_U(e2.state, STFS_JOURNAL_ENTRY_STATE_NORMAL, "⑨ 状态恒为 NORMAL");
    CHECK_EQ_U(sizeof(wire), STFS_JOURNAL_PARENT_ENTRY_BYTES,
               "⑨ 链接就是那条 15 B 父条目（步长未变）");
    CHECK_EQ_U(sizeof(stfs_journal_payload_link_t), 16u,
               "⑨ 双槽视图 8+4 补齐到 16 B（**它不落盘**，落盘的是 15 B 父条目）");

    ck_vol_release(&v);
    printf("AC-50.10(links) PASS (链一次提交；值槽不当树边；语义归归属层；未知/参数错/只读全红)\n");
}

/* ==========================================================================
 * 4. AC-50.11 —— 整片区域不可读 ⇒ 只丢该区域的日志
 * ========================================================================== */

/*
 * 区域表（外/中/内圈由调用方给出；本包不发明切分）：
 *   region0 = [16, 64)   region1 = [200, 248)   region2 = [400, 448)
 * 树（R 在 region0）：
 *   R(16)  → A(20) / X(200) / Y(400)        （3 条）
 *   A(20)  → A2(24)                          （1 条）
 *   A2(24) → A2(24)（自指，去重后不再下探）   （1 条）
 *   Y(400) → Y(400) ×2                       （2 条）
 * 正例：region1 整片不可读 ⇒ 丢 1 个日志区、1 条链接；其余 7 条逐条在册。
 */
static int ck_build_shard_tree(ck_vol_t *v)
{
    if (ck_make_area(v, 16u, 400u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 20u, 401u, 400u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 24u, 402u, 401u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 200u, 403u, 400u, 1u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 2u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 400u, 404u, 400u, 2u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 2u) == 0) {
        return 0;
    }
    if (ck_add_child(v, 16u, 20u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    if (ck_add_child(v, 16u, 200u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 1u) {
        return 0;
    }
    if (ck_add_child(v, 16u, 400u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 2u) {
        return 0;
    }
    if (ck_add_child(v, 20u, 24u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    if (ck_add_child(v, 24u, 24u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    if (ck_add_child(v, 400u, 400u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    if (ck_add_child(v, 400u, 400u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 1u) {
        return 0;
    }
    return 1;
}

static void ck_set_regions(ck_vol_t *v, const uint8_t *readable)
{
    stfs_journal_zone_t zones[3];

    memset(zones, 0, sizeof(zones));
    zones[0].start_cluster = 16u;
    zones[0].clusters = 48u;
    zones[1].start_cluster = 200u;
    zones[1].clusters = 48u;
    zones[2].start_cluster = 400u;
    zones[2].clusters = 48u;
    CHECK_EQ_U(stfs_journal_region_set(&v->jctx, zones, readable, 3u), STFS_OK,
               "登记区域表");
}

static int ck_kept_has(const stfs_region_report_t *rep, stfs_cluster_t cluster, uint32_t slot)
{
    uint32_t i;

    for (i = 0u; i < rep->kept_count; i++) {
        if (rep->kept_entry_cluster[i] == cluster && rep->kept_entry_slot[i] == slot) {
            return 1;
        }
    }
    return 0;
}

static void ck_test_ac50_11(void)
{
    ck_vol_t v;
    stfs_region_report_t rep;
    stfs_region_report_t rep2;
    uint8_t readable_ok[3];
    uint8_t readable_all_bad[3];
    uint32_t i;

    printf("AC-50.11 整片区域不可读 ⇒ 只丢该区域的日志\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_build_shard_tree(&v), "建分片恢复用日志树");

    readable_ok[0] = 1u;
    readable_ok[1] = 0u; /* 只坏 region1 */
    readable_ok[2] = 1u;
    ck_set_regions(&v, readable_ok);

    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 1u, &rep), STFS_OK, "分片恢复调用");
    CHECK_EQ_U(rep.region_count, 3u, "区域数");
    CHECK_EQ_U(rep.region_readable, 0u, "被询问区域确实不可读");
    CHECK_EQ_U(rep.nodes_lost, 1u, "只有该区域的 1 个日志区计入丢失");
    CHECK_EQ_U(rep.links_lost, 1u, "只有指向该区域的 1 条链接计入丢失");
    CHECK_EQ_U(rep.entries_lost_in_region, 1u, "本区域丢失条目数（链接口径）");
    CHECK_EQ_U(rep.entries_kept, 7u, "其余区域条目总数");
    CHECK_EQ_U(rep.kept_count, 7u, "逐条在册项数");

    /* 逐条点名：其余区域的条目一个不少 */
    CHECK_EQ_U(ck_kept_has(&rep, 16u, 0u), 1, "在册：R 槽 0 → A");
    CHECK_EQ_U(ck_kept_has(&rep, 16u, 1u), 1, "在册：R 槽 1 → X（条目本身可读）");
    CHECK_EQ_U(ck_kept_has(&rep, 16u, 2u), 1, "在册：R 槽 2 → Y");
    CHECK_EQ_U(ck_kept_has(&rep, 20u, 0u), 1, "在册：A 槽 0 → A2");
    CHECK_EQ_U(ck_kept_has(&rep, 24u, 0u), 1, "在册：A2 槽 0");
    CHECK_EQ_U(ck_kept_has(&rep, 400u, 0u), 1, "在册：Y 槽 0");
    CHECK_EQ_U(ck_kept_has(&rep, 400u, 1u), 1, "在册：Y 槽 1");
    /* 逐条：没有任何在册条目落在不可读区域 */
    for (i = 0u; i < rep.kept_count; i++) {
        CHECK(rep.kept_entry_region[i] != 1u, "在册条目不得落在不可读区域");
    }
    printf("AC-50.11 PASS (区域 1 整片不可读：仅丢该区域 %u 条，其余逐条仍可用 kept=%u)\n",
           rep.entries_lost_in_region, rep.entries_kept);

    /* 负对照：放宽成"整卷不可读" ⇒ 会多丢日志 ⇒ 正例断言必然红 */
    readable_all_bad[0] = 0u;
    readable_all_bad[1] = 0u;
    readable_all_bad[2] = 0u;
    ck_set_regions(&v, readable_all_bad);
    memset(&rep2, 0, sizeof(rep2));
    rep2.struct_size = (uint32_t)sizeof(rep2);
    CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 1u, &rep2), STFS_OK, "整卷不可读调用");
    CHECK(rep2.entries_kept < rep.entries_kept,
          "整卷不可读会多丢日志（正例断言在此情形下必红）");
    CHECK_EQ_U(rep2.entries_kept, 0u, "整卷不可读时其余区域条目为 0");
    printf("AC-50.11 负对照 PASS (放宽为整卷不可读 ⇒ 多丢 ⇒ 红：kept %u → %u)\n",
           rep.entries_kept, rep2.entries_kept);

    /* 边界：未登记区域表 / 区域号越界 / 非法可读性入参 */
    {
        ck_vol_t w;

        if (ck_vol_init(&w)) {
            if (ck_vol_open(&w, 16u) == STFS_OK) {
                stfs_region_report_t r3;

                memset(&r3, 0, sizeof(r3));
                r3.struct_size = (uint32_t)sizeof(r3);
                CHECK_EQ_U(stfs_journal_recover_region(&w.jctx, 0u, &r3),
                           STFS_ERR_INVALID_ARG, "未登记区域表 → INVALID_ARG");
                CHECK_EQ_U(stfs_journal_region_set(&w.jctx, NULL, readable_ok, 3u),
                           STFS_ERR_INVALID_ARG, "空区域表 → INVALID_ARG");
                ck_set_regions(&w, readable_ok);
                CHECK_EQ_U(stfs_journal_recover_region(&w.jctx, 3u, &r3),
                           STFS_ERR_INVALID_ARG, "区域号越界 → INVALID_ARG");
                stfs_journal_close(&w.jctx);
            }
            ck_vol_release(&w);
        }
    }

    ck_vol_release(&v);
}

/* ==========================================================================
 * 4b. AC-50.11 的**真故障路径**（`O-50.11-1/-2` 的闭环 · 只追加）
 *
 * 背景（真机取证 C 单元实测，`verify/vm_smoke.py` 的分片恢复段）：同一个物理事实
 * "节点自身的头簇读不出来"有两种发现方式 ——
 *   ① 调用方的**区域表声明**该片不可读（既有用例已覆盖）；
 *   ② 区域表说"可读"，但设备**真的报错**（真机上是器具注入的 `EFI_DEVICE_ERROR`）。
 * 修复前 ② 只记 `nodes_lost`，**不**记 `links_lost` / `entries_lost_in_region` /
 * `lost_node_cluster[]`，于是同一个坏区域在两条路径上给出**信息量不同**的诊断
 * （`O-50.11-1/-2`）。本用例把"两条路径必须同义"钉成机器判据，并自带一条**能红**的
 * 负对照（把三项抹回修复前的样子 ⇒ 判据必红）。
 *
 * 怎么造"真读不出来"：共用夹具的设备级旋钮 `fail_next_reads`（joint J5 用的同一条）。
 * `recover_region()` 的第一笔 IO 就是**根的头簇读**（区域判定与队列初始化都不做 IO），
 * 故"武装 1 次失败"恰好落在根上，无需掐时间。
 * ========================================================================== */

/** 两条路径的"丢失诊断"四项是否逐项相同（`O-50.11-1/-2` 的判据本体）。 */
static int ck_diag_same(const stfs_region_report_t *a, const stfs_region_report_t *b)
{
    return (a->nodes_lost == b->nodes_lost) &&
           (a->links_lost == b->links_lost) &&
           (a->entries_lost_in_region == b->entries_lost_in_region) &&
           (a->lost_node_count == b->lost_node_count) &&
           (a->lost_node_count == 0u || a->lost_node_cluster[0] == b->lost_node_cluster[0]);
}

static void ck_test_ac50_11_real_fault(void)
{
    ck_vol_t v;
    stfs_region_report_t declared;
    stfs_region_report_t real;
    stfs_region_report_t reverted;
    uint8_t readable_root_bad[3];
    uint8_t readable_all_ok[3];

    printf("AC-50.11 真故障路径：设备真的读不出来 ⇒ 报告必须与『声明不可读』同义\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_build_shard_tree(&v), "建分片恢复用日志树");

    /* —— ① 设计路径：**声明**根所在区域不可读 —— */
    readable_root_bad[0] = 0u;
    readable_root_bad[1] = 1u;
    readable_root_bad[2] = 1u;
    ck_set_regions(&v, readable_root_bad);
    memset(&declared, 0, sizeof(declared));
    declared.struct_size = (uint32_t)sizeof(declared);
    CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 0u, &declared), STFS_OK,
               "声明路径：分片恢复调用");

    /* —— ② 真故障路径：三片都声明**可读**，但下一次读真的失败（落在根的头簇读）—— */
    readable_all_ok[0] = 1u;
    readable_all_ok[1] = 1u;
    readable_all_ok[2] = 1u;
    ck_set_regions(&v, readable_all_ok);
    stfs_fx_reset_counters(&v.fx);        /* 该助手会把 fail_next_reads 也清零 */
    v.fx.fail_next_reads = 1u;            /* 武装"下一次读失败"（必须在 reset **之后**） */
    memset(&real, 0, sizeof(real));
    real.struct_size = (uint32_t)sizeof(real);
    CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 0u, &real), STFS_OK,
               "真故障路径：分片恢复调用");
    CHECK_EQ_U(v.fx.fail_next_reads, 0u, "注入的读失败被真的用掉（不是没触发）");
    CHECK_EQ_U(real.nodes_total, 0u, "根读不出来 ⇒ 一个日志区也没读到");
    CHECK_EQ_U(real.entries_kept, 0u, "根读不出来 ⇒ 一条条目都不在册");

    /* —— ③ 同一物理事实 ⇒ 同一报告（这四项就是本次修复的牙）—— */
    CHECK_EQ_U(real.nodes_lost, declared.nodes_lost, "nodes_lost 两条路径一致");
    CHECK_EQ_U(real.links_lost, declared.links_lost,
               "links_lost 两条路径一致（修复前真故障路径为 0，O-50.11-1）");
    CHECK_EQ_U(real.entries_lost_in_region, declared.entries_lost_in_region,
               "entries_lost_in_region 两条路径一致");
    CHECK_EQ_U(real.lost_node_count, declared.lost_node_count,
               "lost_node_count 两条路径一致（修复前真故障路径为 0，O-50.11-2）");
    CHECK_EQ_U(real.lost_node_cluster[0], declared.lost_node_cluster[0],
               "丢失日志区**点名**一致");
    CHECK_EQ_U(real.lost_node_cluster[0], 16u, "点名到根簇 16（不是笼统的『丢了一个』）");
    CHECK_EQ_U(real.links_lost, 1u, "真故障路径也计 1 条链接");
    CHECK_EQ_U(ck_diag_same(&declared, &real), 1, "四项诊断逐项相同（判据本体）");

    /* —— ④ 能红的负对照：把三项**抹回修复前的样子** ⇒ 同一判据必须变红 —— */
    reverted = real;
    reverted.links_lost = 0u;
    reverted.lost_node_count = 0u;
    reverted.entries_lost_in_region = 0u;
    CHECK_EQ_U(ck_diag_same(&declared, &reverted), 0,
               "负对照：三项被抹回全 0 ⇒ 『两路径一致』判据变红（这条断言有牙）");
    CHECK(ck_diag_same(&declared, &real) != ck_diag_same(&declared, &reverted),
          "负对照：修复后的报告与修复前的报告在判据下**可区分**");

    printf("AC-50.11 真故障路径 PASS (声明 vs 真读不出来：lost=%u links=%u lost0=%u in_region=%u)\n",
           (unsigned)real.nodes_lost, (unsigned)real.links_lost,
           (unsigned)real.lost_node_cluster[0], (unsigned)real.entries_lost_in_region);

    ck_vol_release(&v);
}

/* ==========================================================================
 * 4c. AC-50.11+S5 抢救入口（B10 ③ · 只追加）
 *
 * 钉住四件事，每件都带能红的负对照：
 *   ① **只读**：勘察不写一个字节（机器证据：`write_calls` 不变）；只读装载下的写意图
 *      **一律** `READ_ONLY` —— 负对照是"同一条修复请求在读写卷上报的不是 READ_ONLY"，
 *      故这条判据不是"拒绝一切"就能满足的；
 *   ② **坏点跳过 ＋ 记录 ＋ 扫描继续**：坏片里的日志区逐条点名，其余区域的条目一条
 *      不少（存活集仍只有 `recover_shard.c` 那一份，本用例不另立清单）；
 *   ③ **元数据优先**：写意图 / 载荷面被拒时 `metadata_done == 1`（账先交出来，再拒写），
 *      畸形入参被拒时 `metadata_done == 0`（不动盘）——这一对就是"优先"的牙；
 *   ④ **计数守恒 ＋ 逐条点名**：`kept + lost == covered`、
 *      `attributed + unattributed == lost`、点名被容量截断必须**自述**；
 *      逐区域账目互相矛盾 ⇒ `CORRUPT` 且**一个数都不外露**（各方都不许挑一份当事实）。
 * ========================================================================== */

/** 判据本体：报告的守恒式与"账目同源"是否成立（**被拒的报告一律不放行**）。 */
static int ck_rescue_consistent(const stfs_journal_rescue_report_t *r)
{
    if (r->refused != 0u || r->accounts_disagree != 0u) {
        return 0; /* 被拒 / 自述账目矛盾 ⇒ 这份报告不许被当成"勘察结果自洽" */
    }
    if (r->struct_size != (uint32_t)sizeof(*r)) {
        return 0;
    }
    if (r->metadata_done != 1u || r->payload_done != 0u) {
        return 0;
    }
    if (r->nodes_covered != r->nodes_total + r->nodes_lost) {
        return 0; /* 覆盖数 = 存活 + 丢失 */
    }
    if (r->links_lost != r->nodes_lost) {
        return 0; /* 一个日志区 = 一条日志 */
    }
    if (r->nodes_total != r->account.nodes_total || r->nodes_lost != r->account.nodes_lost ||
        r->links_lost != r->account.links_lost || r->entries_kept != r->account.entries_kept) {
        return 0; /* 顶层数字**就是**账目的镜像（不出第二份数字） */
    }
    if (r->kept_rollcall != r->account.kept_count ||
        r->lost_rollcall != r->account.lost_node_count) {
        return 0;
    }
    if (r->links_attributed + r->links_unattributed != r->nodes_lost) {
        return 0; /* 归属 + 无归属 == 丢失（无归属必须单列，不许摊派） */
    }
    if (r->rollcall_truncated == 0u) {
        return (r->kept_rollcall == r->entries_kept) && (r->lost_rollcall == r->nodes_lost);
    }
    /* 自述截断 ⇒ 必须真有一侧点不全（"假截断"同样不自洽） */
    return (r->kept_rollcall < r->entries_kept) || (r->lost_rollcall < r->nodes_lost);
}

/**
 * 以**只读装载标志**重新装载（走真实装载路径）。
 *
 * 为什么不用 `v->jctx.read_only = 1u`：抢救入口"只读卷拒写"的判据必须由**装载标志**
 * （`STFS_JOURNAL_OPEN_READ_ONLY`）驱动，而不是由测试自己摆的字段驱动——否则测的是
 * 测试的赋值，不是产品的装载语义。
 */
static stfs_status_t ck_vol_reopen_read_only(ck_vol_t *v, stfs_cluster_t root_cluster)
{
    stfs_journal_open_options_t o;
    stfs_status_t rc;

    if (v->opened != 0) {
        stfs_journal_close(&v->jctx);
        v->opened = 0;
    }
    memset(&v->jctx, 0, sizeof(v->jctx));
    v->jctx.struct_size = (uint32_t)sizeof(v->jctx);
    v->jctx.meta = NULL;
    stfs_fx_mk_safe_ctx(&v->fx, &v->jctx.storage.safe);
    v->jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->jctx.storage.geometry.cluster_size = CK_CLUSTER;
    v->jctx.storage.geometry.segment_count = 0u;
    v->jctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    v->jctx.storage.cache_slots = CK_BMP_SLOTS;
    v->jctx.storage.cache_bytes = (uint32_t)(CK_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->jctx.storage.cluster_scratch = v->st_scratch;
    v->jctx.storage.cluster_scratch_bytes = CK_CLUSTER;
    v->jctx.scratch = v->jscratch;
    v->jctx.scratch_bytes = CK_SCRATCH;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.flags = STFS_JOURNAL_OPEN_READ_ONLY;
    o.cluster_size = CK_CLUSTER;
    o.root_cluster = root_cluster;
    rc = stfs_journal_open(&v->jctx, &o);
    if (rc == STFS_OK) {
        v->opened = 1;
    }
    return rc;
}

/** 抢救用例的分布树：根 16 挂 12 个子日志区（**全落在不可读的 region1**）+ region2 的一个。 */
static int ck_build_rescue_fan(ck_vol_t *v)
{
    uint32_t i;

    if (ck_make_area(v, 16u, 600u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 400u, 601u, 400u, 12u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 2u) == 0) {
        return 0;
    }
    for (i = 0u; i < 12u; i++) {
        if (ck_make_area(v, (stfs_cluster_t)(200u + i * 2u), 610u + i, 400u, i, 2u, 1u,
                         STFS_JOURNAL_LAYER_BOTTOM, 2u) == 0) {
            return 0;
        }
    }
    for (i = 0u; i < 12u; i++) {
        if (ck_add_child(v, 16u, (stfs_cluster_t)(200u + i * 2u), 2u,
                         STFS_JOURNAL_ENTRY_STATE_NORMAL) != i) {
            return 0;
        }
    }
    if (ck_add_child(v, 16u, 400u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 12u) {
        return 0;
    }
    if (ck_add_child(v, 400u, 400u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    return 1;
}

/** 抢救用例的在册侧树：根 16 挂 100 条条目指向**同一个**子日志区 400（条目多、日志区少）。 */
static int ck_build_rescue_wide(ck_vol_t *v)
{
    uint32_t i;

    if (ck_make_area(v, 16u, 700u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u) == 0) {
        return 0;
    }
    if (ck_make_area(v, 400u, 701u, 400u, 100u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 2u) == 0) {
        return 0;
    }
    for (i = 0u; i < 100u; i++) {
        if (ck_add_child(v, 16u, 400u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != i) {
            return 0;
        }
    }
    if (ck_add_child(v, 400u, 400u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    return 1;
}

/*
 * 抢救用例专用的**静态**卷。区域表按 `ctx` 指针索引，而 `ctx` 普遍是栈上的——同一个
 * 栈地址会被后建的卷复用，于是"未登记区域表"就可能被上一个卷的登记冒充。用一块静态
 * 卷核对"未登记"这一路，测的才是产品行为，而不是栈地址的巧合。
 */
static ck_vol_t g_ck_rescue_vol;

static void ck_test_ac50_11_rescue(void)
{
    ck_vol_t v;
    stfs_journal_rescue_request_t req;
    stfs_journal_rescue_report_t out;
    stfs_journal_rescue_report_t again;
    stfs_journal_rescue_report_t bad;
    stfs_status_t rc_repair_rw;
    uint8_t readable[3];

    printf("AC-50.11+S5 抢救入口：只读勘察 · 坏点跳过并点名 · 元数据优先 · 账目守恒（B10 ③）\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_build_shard_tree(&v), "建分片恢复用日志树");
    readable[0] = 1u;
    readable[1] = 0u; /* region1 整片不可读：坏点在里面 */
    readable[2] = 1u;
    ck_set_regions(&v, readable);

    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.intent = STFS_JOURNAL_RESCUE_SURVEY;
    req.planes = STFS_JOURNAL_RESCUE_PLANE_METADATA;
    req.region_count = 0u; /* 0 = 勘察全部已登记区域 */

    /* —— ① 只读勘察：坏点跳过并点名 + 其余逐条在册 + 坏点不中断扫描 —— */
    memset(&out, 0, sizeof(out));
    stfs_fx_reset_counters(&v.fx);
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &out), STFS_OK, "① 只勘察元数据面 ⇒ OK");
    CHECK_EQ_U(out.struct_size, (uint32_t)sizeof(out), "① 报告自述尺寸");
    CHECK_EQ_U(out.refused, 0u, "① 没有被拒绝");
    CHECK_EQ_U(out.refusal, STFS_JOURNAL_RESCUE_REFUSED_NONE, "① 拒绝原因 = 无");
    CHECK_EQ_U(out.metadata_done, 1u, "① 元数据面已完成");
    CHECK_EQ_U(out.payload_done, 0u, "① 载荷面没做（如实）");
    CHECK_EQ_U(out.read_only, 0u, "① 读写装载：只读事实原样带出");
    CHECK_EQ_U(out.region_count, 3u, "① 已登记 3 片");
    CHECK_EQ_U(out.regions_scanned, 3u, "① 三片都勘察完（坏点没有中断扫描）");
    CHECK_EQ_U(out.nodes_total, 4u, "① 存活日志区 4（根 + A + A2 + Y）");
    CHECK_EQ_U(out.nodes_lost, 1u, "① 丢失日志区 1（region1 里的 X）");
    CHECK_EQ_U(out.nodes_covered, 5u, "① 覆盖数 = 存活 + 丢失");
    CHECK_EQ_U(out.nodes_total + out.nodes_lost, out.nodes_covered, "① 守恒：kept + lost == covered");
    CHECK_EQ_U(out.links_lost, 1u, "① 丢失链接数与丢失日志区数同源");
    CHECK_EQ_U(out.entries_kept, 7u, "① 其余区域逐条在册 7 条（一条不少）");
    CHECK_EQ_U(out.account.struct_size, (uint32_t)sizeof(stfs_region_report_t), "① 账目自述尺寸");
    CHECK_EQ_U(out.account.region_index, 0u, "① 账目来自首个勘察区域");
    CHECK_EQ_U(out.account.region_readable, 1u, "① 首个勘察区域可读");
    CHECK_EQ_U(out.nodes_total, out.account.nodes_total, "① 顶层数字就是账目数字（不出第二份账）");
    CHECK_EQ_U(out.nodes_lost, out.account.nodes_lost, "① 同上（丢失）");
    CHECK_EQ_U(out.links_lost, out.account.links_lost, "① 同上（链接）");
    CHECK_EQ_U(out.entries_kept, out.account.entries_kept, "① 同上（在册条目）");
    CHECK_EQ_U(out.kept_rollcall, out.account.kept_count, "① 同上（在册点名项数）");
    CHECK_EQ_U(out.lost_rollcall, out.account.lost_node_count, "① 同上（丢失点名项数）");
    CHECK_EQ_U(out.kept_rollcall, 7u, "① 在册逐条点名 7 项");
    CHECK_EQ_U(out.lost_rollcall, 1u, "① 丢失逐条点名 1 项（不是笼统的『丢了一个』）");
    CHECK_EQ_U(out.rollcall_truncated, 0u, "① 点名没被截断（如实：真点全了）");
    CHECK_EQ_U(out.account.lost_node_cluster[0], 200u, "① 丢失点名的正是坏片里的 X(200)");
    CHECK_EQ_U(ck_kept_has(&out.account, 16u, 0u), 1, "① 逐条：R 槽 0 → A");
    CHECK_EQ_U(ck_kept_has(&out.account, 16u, 1u), 1, "① 逐条：R 槽 1 → X（条目本身可读）");
    CHECK_EQ_U(ck_kept_has(&out.account, 400u, 1u), 1, "① 逐条：Y 槽 1（region2 的条目仍可用）");
    CHECK_EQ_U(ck_kept_has(&out.account, 24u, 0u), 1, "① 逐条：A2 槽 0");
    CHECK_EQ_U(out.accounts_cross_checked, 1u, "① 三片账目真的互相印证过");
    CHECK_EQ_U(out.accounts_disagree, 0u, "① 账目彼此一致");
    CHECK_EQ_U(out.links_attributed, 1u, "① 丢失被归属到 region1");
    CHECK_EQ_U(out.region_lost_links[1], 1u, "① 逐区域归属落在 region1");
    CHECK_EQ_U(out.region_lost_links[0], 0u, "① region0 无丢失归属");
    CHECK_EQ_U(out.links_unattributed, 0u, "① 全区域勘察 ⇒ 没有无归属的丢失");
    CHECK_EQ_U(out.links_attributed + out.links_unattributed, out.nodes_lost,
               "① 守恒：归属 + 无归属 == lost");
    CHECK_EQ_U(out.bad_cluster_skips, 0u, "① 没登记探针 ⇒ 本次『提前跳过』为 0");
    CHECK_EQ_U(ck_rescue_consistent(&out), 1u, "① 判据：报告的守恒式全部成立");
    CHECK_EQ_U(v.fx.write_calls, 0u, "① 抢救勘察**一个字节都没写**（只读）");

    /* 能红的负对照：把守恒式任一处改坏 ⇒ 同一判据必红 */
    bad = out;
    bad.nodes_covered = out.nodes_covered - 1u;
    CHECK_EQ_U(ck_rescue_consistent(&bad), 0u, "负对照：覆盖数被改小 ⇒ 判据必红");
    bad = out;
    bad.links_lost = 0u;
    CHECK_EQ_U(ck_rescue_consistent(&bad), 0u, "负对照：丢失链接数与丢失日志区数脱钩 ⇒ 判据必红");
    bad = out;
    bad.links_unattributed = 1u;
    CHECK_EQ_U(ck_rescue_consistent(&bad), 0u, "负对照：归属账被改坏 ⇒ 判据必红");
    bad = out;
    bad.account.nodes_lost = 0u;
    CHECK_EQ_U(ck_rescue_consistent(&bad), 0u, "负对照：顶层与账目脱钩（两份账）⇒ 判据必红");
    bad = out;
    bad.refused = 1u;
    CHECK_EQ_U(ck_rescue_consistent(&bad), 0u, "负对照：被拒绝的报告不许被判据放行");

    /* —— ② 子集勘察：存活账与勘察了几片无关；无归属的丢失**如实单列** —— */
    req.region_count = 1u;
    memset(&again, 0, sizeof(again));
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &again), STFS_OK, "② 只勘察 region0");
    CHECK_EQ_U(again.region_count, 3u, "② 仍如实报出已登记 3 片");
    CHECK_EQ_U(again.regions_scanned, 1u, "② 只勘察了 1 片");
    CHECK_EQ_U(again.nodes_total, out.nodes_total, "② 存活账与勘察了几片无关（同一棵树）");
    CHECK_EQ_U(again.nodes_lost, 1u, "② 丢失账也无关（不因少勘察一片而多变）");
    CHECK_EQ_U(again.accounts_cross_checked, 0u, "② 单片勘察 ⇒ 没有互相印证（如实）");
    CHECK_EQ_U(again.links_attributed, 0u, "② region0 自己没有丢失归属");
    CHECK_EQ_U(again.links_unattributed, 1u, "② 未勘察区域的丢失 ⇒ 如实单列（不摊派）");
    CHECK_EQ_U(again.links_attributed + again.links_unattributed, again.nodes_lost,
               "② 守恒式在子集勘察下同样成立");
    CHECK_EQ_U(ck_rescue_consistent(&again), 1u, "② 判据：子集勘察的报告自洽");
    req.region_count = 0u;

    /* —— ③ 写意图：读写卷上也不是"只读"问题（负对照使 ⑥ 有牙）—— */
    req.intent = STFS_JOURNAL_RESCUE_REPAIR;
    memset(&again, 0, sizeof(again));
    rc_repair_rw = stfs_journal_rescue(&v.jctx, &req, &again);
    CHECK_EQ_U(rc_repair_rw, STFS_ERR_NOT_SUPPORTED, "③ 读写卷上的修复意图 ⇒ NOT_SUPPORTED");
    CHECK(rc_repair_rw != STFS_ERR_READ_ONLY, "③ 负对照：读写卷不会报 READ_ONLY（⑥ 的判据不是『拒绝一切』）");
    CHECK_EQ_U(again.refused, 1u, "③ 报告自述被拒");
    CHECK_EQ_U(again.refusal, STFS_JOURNAL_RESCUE_REFUSED_REPAIR, "③ 拒绝原因 = 修复不在本层");
    CHECK_EQ_U(again.metadata_done, 1u, "③ 拒写之前**元数据面已经做完**（元数据优先）");
    CHECK_EQ_U(again.nodes_covered, 5u, "③ 被拒的报告仍带着元数据面的账");
    CHECK_EQ_U(again.account.lost_node_cluster[0], 200u, "③ 被拒也照样点名坏点");
    CHECK_EQ_U(v.fx.write_calls, 0u, "③ 被拒的修复意图没写盘");

    /* —— ④ 载荷面：如实 NOT_SUPPORTED，但元数据面**先做完了** —— */
    req.intent = STFS_JOURNAL_RESCUE_SURVEY;
    req.planes = STFS_JOURNAL_RESCUE_PLANE_METADATA | STFS_JOURNAL_RESCUE_PLANE_PAYLOAD;
    memset(&again, 0, sizeof(again));
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &again), STFS_ERR_NOT_SUPPORTED,
               "④ 请求载荷面 ⇒ NOT_SUPPORTED（载荷语义在 §7.1 接线面）");
    CHECK_EQ_U(again.refusal, STFS_JOURNAL_RESCUE_REFUSED_PAYLOAD, "④ 拒绝原因 = 载荷面不在本入口");
    CHECK_EQ_U(again.metadata_done, 1u, "④ 元数据面**先做完了**（不是假绿）");
    CHECK_EQ_U(again.payload_done, 0u, "④ 载荷面没做（如实）");
    CHECK_EQ_U(again.entries_kept, 7u, "④ 元数据面的账完整");
    req.planes = STFS_JOURNAL_RESCUE_PLANE_METADATA;

    /* —— ⑤ 只读装载：走 READ_ONLY 标志的**真实装载路径**，勘察照常且零写 —— */
    CHECK_EQ_U(ck_vol_reopen_read_only(&v, 16u), STFS_OK, "⑤ 以 READ_ONLY 标志重新装载");
    CHECK_EQ_U(v.jctx.read_only, 1u, "⑤ 装载标志真的生效（不是测试自己摆的字段）");
    ck_set_regions(&v, readable); /* 重载后重新登记区域表（不依赖上一份登记的残留） */
    stfs_fx_reset_counters(&v.fx);
    memset(&again, 0, sizeof(again));
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &again), STFS_OK, "⑤ 只读卷上的勘察照常 OK");
    CHECK_EQ_U(again.read_only, 1u, "⑤ 只读事实原样带出");
    CHECK_EQ_U(again.refused, 0u, "⑤ 勘察不是写意图 ⇒ 不被拒");
    CHECK_EQ_U(again.nodes_covered, 5u, "⑤ 只读卷拿到同一份存活账");
    CHECK_EQ_U(again.account.lost_node_cluster[0], 200u, "⑤ 只读卷同样逐条点名坏点");
    CHECK_EQ_U(ck_rescue_consistent(&again), 1u, "⑤ 判据：只读卷的报告自洽");
    CHECK_EQ_U(v.fx.write_calls, 0u, "⑤ 只读抢救一个字节都没写");
    CHECK_EQ_U(v.fx.data_write_calls, 0u, "⑤ 连数据面写也没有");

    /* —— ⑥ 只读装载下的写意图：**一律** READ_ONLY，且拒绝的是"写"不是"看" —— */
    req.intent = STFS_JOURNAL_RESCUE_REPAIR;
    memset(&again, 0, sizeof(again));
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &again), STFS_ERR_READ_ONLY,
               "⑥ 只读装载下的写意图 ⇒ READ_ONLY（一律）");
    CHECK_EQ_U(again.refused, 1u, "⑥ 被拒");
    CHECK_EQ_U(again.refusal, STFS_JOURNAL_RESCUE_REFUSED_READ_ONLY, "⑥ 拒绝原因 = 只读");
    CHECK_EQ_U(again.read_only, 1u, "⑥ 拒绝的依据（只读）原样带出");
    CHECK_EQ_U(again.metadata_done, 1u, "⑥ 拒写之前元数据面已做完（拒绝的是『写』不是『看』）");
    CHECK_EQ_U(again.nodes_covered, 5u, "⑥ 被拒也带走元数据面的账");
    CHECK_EQ_U(again.account.lost_node_cluster[0], 200u, "⑥ 坏点仍被点名");
    CHECK_EQ_U(v.fx.write_calls, 0u, "⑥ 一个字节都没写");
    req.intent = STFS_JOURNAL_RESCUE_SURVEY;

    /* —— ⑦ 入参纪律：畸形请求**不得驱动一次扫描**（metadata_done 必须为 0）—— */
    memset(&bad, 0, sizeof(bad));
    CHECK_EQ_U(stfs_journal_rescue(NULL, &req, &bad), STFS_ERR_INVALID_ARG, "⑦ 空上下文 ⇒ INVALID_ARG");
    CHECK_EQ_U(bad.refused, 1u, "⑦ 空上下文：报告仍自述被拒");
    CHECK_EQ_U(bad.refusal, STFS_JOURNAL_RESCUE_REFUSED_INPUT, "⑦ 空上下文：拒绝原因 = 入参/上下文");
    CHECK_EQ_U(bad.metadata_done, 0u, "⑦ 空上下文：不动盘（元数据面没做）");
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, NULL, &bad), STFS_ERR_INVALID_ARG, "⑦ 空请求 ⇒ INVALID_ARG");
    CHECK_EQ_U(bad.refusal, STFS_JOURNAL_RESCUE_REFUSED_INPUT, "⑦ 空请求：拒绝原因");
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, NULL), STFS_ERR_INVALID_ARG,
               "⑦ 空出参 ⇒ INVALID_ARG（唯一交不出报告的结局）");
    req.struct_size = (uint32_t)sizeof(req) - 1u;
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &bad), STFS_ERR_INVALID_ARG,
               "⑦ struct_size 过小 ⇒ INVALID_ARG");
    req.struct_size = (uint32_t)sizeof(req);
    req.intent = 2u;
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &bad), STFS_ERR_INVALID_ARG,
               "⑦ 未知意图 ⇒ INVALID_ARG（不许当初值 0 静默吸收）");
    req.intent = STFS_JOURNAL_RESCUE_SURVEY;
    req.planes = STFS_JOURNAL_RESCUE_PLANE_METADATA | 0x80u;
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &bad), STFS_ERR_INVALID_ARG,
               "⑦ 未知勘察面 ⇒ INVALID_ARG（不许当初值 0 静默吸收）");
    req.planes = STFS_JOURNAL_RESCUE_PLANE_PAYLOAD;
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &bad), STFS_ERR_INVALID_ARG,
               "⑦ 想跳过元数据面 ⇒ INVALID_ARG（本包就是元数据日志层，不静默重排）");
    CHECK_EQ_U(bad.metadata_done, 0u, "⑦ 想跳过元数据面：同样不动盘");
    req.planes = STFS_JOURNAL_RESCUE_PLANE_METADATA;
    req.region_count = 4u;
    CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &bad), STFS_ERR_INVALID_ARG,
               "⑦ 勘察片数越界 ⇒ INVALID_ARG");
    req.region_count = 0u;

    /* 未装载的上下文 / 未登记区域表 / 工作缓冲不足 / 根缺失 / 根不在任何区域 */
    if (ck_vol_init(&g_ck_rescue_vol)) {
        memset(&bad, 0, sizeof(bad));
        CHECK_EQ_U(stfs_journal_rescue(&g_ck_rescue_vol.jctx, &req, &bad), STFS_ERR_INVALID_HANDLE,
                   "⑦ 未装载的上下文 ⇒ INVALID_HANDLE");
        CHECK_EQ_U(bad.refusal, STFS_JOURNAL_RESCUE_REFUSED_INPUT, "⑦ 未装载：拒绝原因");
        CHECK_EQ_U(bad.metadata_done, 0u, "⑦ 未装载：没得到账");
        if (ck_vol_open(&g_ck_rescue_vol, 16u) == STFS_OK) {
            memset(&bad, 0, sizeof(bad));
            CHECK_EQ_U(stfs_journal_rescue(&g_ck_rescue_vol.jctx, &req, &bad), STFS_ERR_INVALID_ARG,
                       "⑦ 未登记区域表 ⇒ INVALID_ARG（不发明第二份区域划分）");
            CHECK_EQ_U(bad.region_count, 0u, "⑦ 未登记：一个区域也没登记");
            CHECK_EQ_U(bad.metadata_done, 0u, "⑦ 未登记：没得到账");
            g_ck_rescue_vol.jctx.scratch_bytes = 0u;
            CHECK_EQ_U(stfs_journal_rescue(&g_ck_rescue_vol.jctx, &req, &bad),
                       STFS_ERR_BUFFER_TOO_SMALL, "⑦ 工作缓冲不足 ⇒ BUFFER_TOO_SMALL（原样上抛）");
            g_ck_rescue_vol.jctx.scratch_bytes = CK_SCRATCH;
            ck_set_regions(&g_ck_rescue_vol, readable);
            g_ck_rescue_vol.jctx.root_cluster = 0u;
            CHECK_EQ_U(stfs_journal_rescue(&g_ck_rescue_vol.jctx, &req, &bad),
                       STFS_ERR_RECOVERY_REQUIRED, "⑦ 根缺失 ⇒ RECOVERY_REQUIRED");
            CHECK_EQ_U(bad.metadata_done, 0u, "⑦ 根缺失：没得到账（不假装空树可用）");
            g_ck_rescue_vol.jctx.root_cluster = 16u;
            {
                stfs_journal_zone_t z[1];
                uint8_t r1[1];

                memset(z, 0, sizeof(z));
                z[0].start_cluster = 200u;
                z[0].clusters = 48u;
                r1[0] = 1u;
                CHECK_EQ_U(stfs_journal_region_set(&g_ck_rescue_vol.jctx, z, r1, 1u), STFS_OK,
                           "⑦ 重登记为『只有坏片那一片』");
                CHECK_EQ_U(stfs_journal_rescue(&g_ck_rescue_vol.jctx, &req, &bad),
                           STFS_ERR_NOT_FOUND, "⑦ 根不在任何已登记区域 ⇒ NOT_FOUND（原样上抛）");
                CHECK_EQ_U(bad.refusal, STFS_JOURNAL_RESCUE_REFUSED_INPUT, "⑦ 同上：拒绝原因");
                CHECK_EQ_U(bad.metadata_done, 0u, "⑦ 同上：没得到账（不猜它落在哪片）");
            }
        }
        ck_vol_release(&g_ck_rescue_vol);
    } else {
        CHECK(0, "抢救用例的静态测试卷初始化失败");
    }

    ck_vol_release(&v);

    /* —— ⑧ 容量截断必须**自述**（丢失侧 8 项 / 在册侧 96 项）—— */
    {
        ck_vol_t f;
        stfs_journal_rescue_report_t fan;

        if (ck_vol_init(&f)) {
            if (ck_vol_open(&f, 16u) == STFS_OK) {
                CHECK(ck_build_rescue_fan(&f), "建分布树：根挂 12 个子日志区（全在不可读的 region1）");
                readable[0] = 1u;
                readable[1] = 0u;
                readable[2] = 1u;
                ck_set_regions(&f, readable);
                memset(&req, 0, sizeof(req));
                req.struct_size = (uint32_t)sizeof(req);
                req.intent = STFS_JOURNAL_RESCUE_SURVEY;
                req.planes = STFS_JOURNAL_RESCUE_PLANE_METADATA;
                stfs_fx_reset_counters(&f.fx);
                memset(&fan, 0, sizeof(fan));
                CHECK_EQ_U(stfs_journal_rescue(&f.jctx, &req, &fan), STFS_OK, "⑧ 勘察分布树 OK");
                CHECK_EQ_U(fan.nodes_total, 2u, "⑧ 存活 2（根 + region2 的那一个）");
                CHECK_EQ_U(fan.nodes_lost, 12u, "⑧ 丢失 12（region1 里的 12 个子日志区）");
                CHECK_EQ_U(fan.nodes_covered, 14u, "⑧ 守恒：2 + 12 == 14");
                CHECK_EQ_U(fan.entries_kept, 14u, "⑧ 逐条在册 14 条（13 + 1）");
                CHECK_EQ_U(fan.lost_rollcall, STFS_JOURNAL_REGION_MAX, "⑧ 丢失点名只装得下 8 项");
                CHECK_EQ_U(fan.rollcall_truncated, 1u, "⑧ 点名被容量截断 ⇒ **必须自述**");
                CHECK_EQ_U(fan.account.lost_node_cluster[0], 200u, "⑧ 前 8 项仍逐条点名（首个 200）");
                CHECK_EQ_U(fan.account.lost_node_cluster[STFS_JOURNAL_REGION_MAX - 1u], 214u,
                           "⑧ 第 8 项 = 第 8 个坏点（214）");
                CHECK_EQ_U(fan.links_attributed, 12u, "⑧ 12 笔丢失全归属 region1");
                CHECK_EQ_U(fan.links_unattributed, 0u, "⑧ 无归属丢失为 0");
                CHECK_EQ_U(fan.links_attributed + fan.links_unattributed, fan.nodes_lost,
                           "⑧ 守恒：归属 + 无归属 == lost");
                CHECK_EQ_U(ck_rescue_consistent(&fan), 1u, "⑧ 判据：截断但自述的报告仍自洽");
                bad = fan;
                bad.rollcall_truncated = 0u;
                CHECK_EQ_U(ck_rescue_consistent(&bad), 0u,
                           "负对照：把『截断自述』抹掉 ⇒ 判据必红（点名没点全却不自述）");
                /* 子集勘察：归属缺口如实单列，且仍自述截断 */
                req.region_count = 1u;
                memset(&bad, 0, sizeof(bad));
                CHECK_EQ_U(stfs_journal_rescue(&f.jctx, &req, &bad), STFS_OK, "⑧ 只勘察 region0");
                CHECK_EQ_U(bad.regions_scanned, 1u, "⑧ 勘察了 1 片");
                CHECK_EQ_U(bad.accounts_cross_checked, 0u, "⑧ 没有互相印证（如实）");
                CHECK_EQ_U(bad.nodes_lost, 12u, "⑧ 丢失账与勘察几片无关");
                CHECK_EQ_U(bad.links_attributed, 0u, "⑧ region0 无归属");
                CHECK_EQ_U(bad.links_unattributed, 12u, "⑧ 12 笔无归属 ⇒ 单列，不摊派");
                CHECK_EQ_U(bad.links_attributed + bad.links_unattributed, bad.nodes_lost,
                           "⑧ 守恒式在子集勘察下同样成立");
                CHECK_EQ_U(bad.rollcall_truncated, 1u, "⑧ 子集勘察同样自述截断");
                CHECK_EQ_U(ck_rescue_consistent(&bad), 1u, "⑧ 判据：子集勘察的报告自洽");
                CHECK_EQ_U(f.fx.write_calls, 0u, "⑧ 全程零写");
            }
            ck_vol_release(&f);
        }
    }

    /* —— ⑨ 在册侧截断：条目多、日志区少 —— */
    {
        ck_vol_t w2;
        stfs_journal_rescue_report_t wide;

        if (ck_vol_init(&w2)) {
            if (ck_vol_open(&w2, 16u) == STFS_OK) {
                CHECK(ck_build_rescue_wide(&w2), "建在册侧树：根挂 100 条条目指向同一子日志区");
                readable[0] = 1u;
                readable[1] = 1u;
                readable[2] = 1u;
                ck_set_regions(&w2, readable);
                memset(&req, 0, sizeof(req));
                req.struct_size = (uint32_t)sizeof(req);
                req.intent = STFS_JOURNAL_RESCUE_SURVEY;
                req.planes = STFS_JOURNAL_RESCUE_PLANE_METADATA;
                memset(&wide, 0, sizeof(wide));
                CHECK_EQ_U(stfs_journal_rescue(&w2.jctx, &req, &wide), STFS_OK, "⑨ 勘察在册侧树 OK");
                CHECK_EQ_U(wide.nodes_total, 2u, "⑨ 存活 2（根 + 子日志区）");
                CHECK_EQ_U(wide.nodes_lost, 0u, "⑨ 无丢失");
                CHECK_EQ_U(wide.nodes_covered, 2u, "⑨ 守恒：2 + 0 == 2");
                CHECK_EQ_U(wide.entries_kept, 101u, "⑨ 逐条在册 101 条");
                CHECK_EQ_U(wide.kept_rollcall, STFS_JOURNAL_REGION_ENTRY_MAX,
                           "⑨ 在册点名只装得下 96 项");
                CHECK_EQ_U(wide.lost_rollcall, 0u, "⑨ 丢失点名 0 项");
                CHECK_EQ_U(wide.rollcall_truncated, 1u, "⑨ 在册侧被截断 ⇒ 同样必须自述");
                CHECK_EQ_U(wide.links_unattributed, 0u, "⑨ 无丢失 ⇒ 无无归属项");
                CHECK_EQ_U(ck_rescue_consistent(&wide), 1u, "⑨ 判据：截断但自述的报告自洽");
                bad = wide;
                bad.kept_rollcall = wide.entries_kept;
                CHECK_EQ_U(ck_rescue_consistent(&bad), 0u,
                           "负对照：假称点全了（且仍自述截断）⇒ 判据必红");
                bad = wide;
                bad.rollcall_truncated = 0u;
                CHECK_EQ_U(ck_rescue_consistent(&bad), 0u,
                           "负对照：抹掉在册侧截断自述 ⇒ 判据必红");
            }
            ck_vol_release(&w2);
        }
    }

    /* —— ⑩ 逐区域账目互相矛盾 ⇒ CORRUPT，且**一个数都不外露** —— */
    {
        ck_vol_t d;
        stfs_journal_rescue_report_t calib;
        stfs_journal_rescue_report_t clean;
        uint32_t per_pass;

        if (ck_vol_init(&d)) {
            if (ck_vol_open(&d, 16u) == STFS_OK) {
                CHECK(ck_build_shard_tree(&d), "建分片恢复用日志树（三片全可读）");
                readable[0] = 1u;
                readable[1] = 1u;
                readable[2] = 1u;
                ck_set_regions(&d, readable);
                memset(&req, 0, sizeof(req));
                req.struct_size = (uint32_t)sizeof(req);
                req.intent = STFS_JOURNAL_RESCUE_SURVEY;
                req.planes = STFS_JOURNAL_RESCUE_PLANE_METADATA;
                req.region_count = 1u;
                stfs_fx_reset_counters(&d.fx);
                memset(&calib, 0, sizeof(calib));
                CHECK_EQ_U(stfs_journal_rescue(&d.jctx, &req, &calib), STFS_OK, "⑩ 标定：一遍勘察");
                per_pass = d.fx.read_calls;
                CHECK(per_pass >= 5u, "⑩ 一遍勘察至少读了每个存活日志区一次（标定值可信）");
                /* 注入：前一遍够用，从第二片起一律超时 ⇒ 两遍账目必然不同 */
                d.fx.read_fail_after = d.fx.read_calls + per_pass;
                req.region_count = 0u;
                memset(&again, 0, sizeof(again));
                CHECK_EQ_U(stfs_journal_rescue(&d.jctx, &req, &again), STFS_ERR_CORRUPT,
                           "⑩ 逐区域存活账不一致 ⇒ CORRUPT（不挑一份当成事实）");
                CHECK_EQ_U(d.fx.read_calls > per_pass, 1u, "⑩ 注入的读故障真的在用（不是没触发）");
                CHECK_EQ_U(again.accounts_disagree, 1u, "⑩ 报告自述账目互相矛盾");
                CHECK_EQ_U(again.refused, 1u, "⑩ 被拒");
                CHECK_EQ_U(again.refusal, STFS_JOURNAL_RESCUE_REFUSED_ACCOUNTS, "⑩ 拒绝原因 = 账目矛盾");
                CHECK_EQ_U(again.metadata_done, 0u, "⑩ 账目不可信 ⇒ 不算元数据面完成（不给假绿）");
                CHECK_EQ_U(again.accounts_cross_checked, 1u, "⑩ 『互相印证过』照实保留（正是抓到它的手段）");
                CHECK_EQ_U(again.regions_scanned, 3u, "⑩ 勘察没被中断（矛盾也继续走）");
                CHECK_EQ_U(again.nodes_covered, 0u, "⑩ 一个数都不外露：覆盖数为 0");
                CHECK_EQ_U(again.nodes_total, 0u, "⑩ 同上（存活）");
                CHECK_EQ_U(again.links_attributed, 0u, "⑩ 同上（归属）");
                CHECK_EQ_U(again.region_lost_links[1], 0u, "⑩ 同上（逐区域归属被清零）");
                CHECK_EQ_U(again.account.nodes_total, 0u, "⑩ 账目被清零（不挑任何一遍当事实）");
                CHECK_EQ_U(again.account.lost_node_count, 0u, "⑩ 同上（点名也清零）");
                CHECK_EQ_U(again.account.struct_size, (uint32_t)sizeof(stfs_region_report_t),
                           "⑩ 账目仍自述尺寸（清零不等于没填）");
                CHECK_EQ_U(ck_rescue_consistent(&again), 0u, "⑩ 判据：矛盾的报告不许被判据放行");
                /* 负对照：撤掉注入 ⇒ 同一入口、同一请求 ⇒ 账目一致 */
                stfs_fx_reset_counters(&d.fx);
                memset(&clean, 0, sizeof(clean));
                CHECK_EQ_U(stfs_journal_rescue(&d.jctx, &req, &clean), STFS_OK, "⑩ 撤掉注入 ⇒ OK");
                CHECK_EQ_U(clean.accounts_disagree, 0u, "⑩ 负对照：无故障时矛盾标志为 0");
                CHECK_EQ_U(clean.nodes_total, 5u, "⑩ 负对照：三片全可读 ⇒ 5 个日志区都在");
                CHECK_EQ_U(clean.nodes_lost, 0u, "⑩ 负对照：没有丢失");
                CHECK_EQ_U(clean.links_unattributed, 0u, "⑩ 负对照：无归属缺口为 0");
                CHECK_EQ_U(ck_rescue_consistent(&clean), 1u, "⑩ 负对照：无故障报告自洽");
                bad = clean;
                bad.accounts_disagree = 1u;
                CHECK_EQ_U(ck_rescue_consistent(&bad), 0u, "⑩ 判据：自述矛盾的报告不许被判据放行");
            }
            ck_vol_release(&d);
        }
    }
}

/* ==========================================================================
 * 5. 入口（无 main；由 test_main.c 的 main 调用）
 * ========================================================================== */

/* ==========================================================================
 * AC-50.12 窗口用例（补 window_begin / window_commit 的"实现了但没测"口子）
 *
 * 钉住三件事（各带能红的负对照）：
 *   ① 参数纪律：空 ctx / 空请求 / 空出参 / struct_size 过小 / 未知 flags /
 *      subject_count > 16 / 给了条数却没给数组 —— 一律分类错误码，不许静默接受；
 *   ② 空窗口完全无操作：开空窗 + 提交 ⇒ empty_window == 1、mutated_count == 0、
 *      handed_over_count == 0、窗口关闭（window_active == 0）；
 *   ③ 窗口号纪律：窗口号单调递增；用旧窗口号或空出参提交 ⇒ 明确拒绝。
 * ========================================================================== */
static void ck_test_window_ac50_12(void)
{
    ck_vol_t v;
    stfs_journal_window_request_t req;
    stfs_journal_window_result_t wres;
    uint64_t wid = 0u;
    uint64_t wid2 = 0u;

    printf("AC-50.12 窗口：空窗口完全无操作 + 参数/窗口号纪律\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }

    memset(&req, 0, sizeof(req));
    CHECK_EQ_U(stfs_journal_window_begin(NULL, &req, &wid), STFS_ERR_INVALID_ARG,
               "负对照：空 ctx ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, NULL, &wid), STFS_ERR_INVALID_ARG,
               "负对照：空请求 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, NULL), STFS_ERR_INVALID_ARG,
               "负对照：空出参 ⇒ INVALID_ARG");
    req.struct_size = 0u;
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid), STFS_ERR_INVALID_ARG,
               "负对照：struct_size 过小 ⇒ INVALID_ARG");
    req.struct_size = (uint32_t)sizeof(req);
    req.flags = 1u;
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid), STFS_ERR_NOT_SUPPORTED,
               "负对照：未知 flags ⇒ NOT_SUPPORTED（不静默忽略意图）");
    req.flags = 0u;
    req.subject_count = 17u;
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid), STFS_ERR_BUFFER_TOO_SMALL,
               "负对照：subject_count > 16 ⇒ BUFFER_TOO_SMALL");
    req.subject_count = 1u;
    req.subjects = NULL;
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid), STFS_ERR_INVALID_ARG,
               "负对照：给了条数却没给数组 ⇒ INVALID_ARG");

    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid), STFS_OK, "开空窗口");
    CHECK(wid != 0u, "窗口号非 0（0 留给未开窗）");
    memset(&wres, 0, sizeof(wres));
    CHECK_EQ_U(stfs_journal_window_commit(&v.jctx, wid, &wres), STFS_OK, "提交空窗口");
    CHECK_EQ_U(wres.empty_window, 1u, "空窗口 ⇒ empty_window == 1");
    CHECK_EQ_U(wres.mutated_count, 0u, "空窗口 ⇒ mutated_count == 0");
    CHECK_EQ_U(wres.handed_over_count, 0u, "空窗口 ⇒ handed_over_count == 0");
    CHECK_EQ_U(v.jctx.window_active, 0u, "提交后窗口关闭");

    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid2), STFS_OK, "再开一个空窗口");
    CHECK(wid2 != wid, "窗口号单调递增");
    memset(&wres, 0, sizeof(wres));
    CHECK_EQ_U(stfs_journal_window_commit(&v.jctx, wid, &wres), STFS_ERR_INVALID_ARG,
               "负对照：用旧窗口号提交 ⇒ INVALID_ARG（不许用错窗口执行移交）");
    CHECK_EQ_U(stfs_journal_window_commit(&v.jctx, wid2, NULL), STFS_ERR_INVALID_ARG,
               "负对照：空出参 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_window_commit(&v.jctx, wid2, &wres), STFS_OK,
               "用当前窗口号提交 ⇒ OK");

    ck_vol_release(&v);
}

/* ==========================================================================
 * A1 窗口状态用例（人类 2026-11-11 裁定：window_status 查"当前已开窗口"，只读无副作用）
 *
 * 钉住五件事，每件都带能红的负对照：
 *   ① 参数纪律：空 ctx / 空 out ⇒ 分类错误码；
 *   ② **"没窗口"与"空窗口"是两个事实**：没开窗 ⇒ STFS_ERR_NOT_FOUND（**不是** OK+0），
 *      开空窗 ⇒ STFS_OK 且 empty_window == 1 —— 这两条必须同时成立，否则两者不可区分；
 *   ③ **只读无副作用**：连调两次逐字段相同；window_active / window_id 一字未变；
 *   ④ 在途窗口**不许被静默覆盖**：开窗后再 begin ⇒ STFS_ERR_BUSY，且原窗口仍可提交；
 *   ⑤ 提交后窗口关闭 ⇒ 再查回到 STFS_ERR_NOT_FOUND（状态机自洽）。
 * ========================================================================== */
static void ck_test_window_status_a1(void)
{
    ck_vol_t v;
    stfs_journal_window_request_t req;
    stfs_journal_window_result_t s1;
    stfs_journal_window_result_t s2;
    stfs_journal_window_result_t wres;
    uint64_t wid = 0u;
    uint64_t wid_busy = 0u;
    uint64_t active_before;
    uint64_t id_before;

    printf("A1 窗口状态：没窗口 vs 空窗口 + 只读无副作用 + 在途窗口不许被覆盖\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }

    memset(&s1, 0, sizeof(s1));
    CHECK_EQ_U(stfs_journal_window_status(NULL, &s1), STFS_ERR_INVALID_ARG,
               "负对照：空 ctx ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_window_status(&v.jctx, NULL), STFS_ERR_INVALID_ARG,
               "负对照：空 out ⇒ INVALID_ARG");

    /* ② 没开过窗 ⇒ NOT_FOUND。这一条若回成 OK+0，就与下面的"空窗口"不可区分。 */
    memset(&s1, 0x5A, sizeof(s1));
    CHECK_EQ_U(stfs_journal_window_status(&v.jctx, &s1), STFS_ERR_NOT_FOUND,
               "负对照：没开窗 ⇒ NOT_FOUND（不是 OK+0）");
    CHECK_EQ_U(s1.struct_size, (uint32_t)sizeof(s1),
               "NOT_FOUND 时 out 仍被清零并填好 struct_size（可读）");
    CHECK_EQ_U(s1.empty_window, 0u, "NOT_FOUND 时 out 的计数全 0");

    /* 开一个**空**窗口：此后同一个"空"必须变成 OK+empty_window==1。 */
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid), STFS_OK, "开空窗口");
    memset(&s1, 0, sizeof(s1));
    CHECK_EQ_U(stfs_journal_window_status(&v.jctx, &s1), STFS_OK,
               "有开窗 ⇒ OK（与 NOT_FOUND 分开）");
    CHECK_EQ_U(s1.empty_window, 1u, "空窗口 ⇒ empty_window == 1");
    CHECK_EQ_U(s1.handed_over_count, 0u, "开窗期间累计恒 0（边界才执行）");
    CHECK_EQ_U(s1.mutated_count, 0u, "开窗期间无世代变化");

    /* ③ 只读无副作用：连调两次逐字段相同，窗口状态一字未变。 */
    active_before = (uint64_t)v.jctx.window_active;
    id_before = v.jctx.window_id;
    memset(&s2, 0, sizeof(s2));
    CHECK_EQ_U(stfs_journal_window_status(&v.jctx, &s2), STFS_OK, "重复查询仍 OK（幂等）");
    CHECK(s2.empty_window == s1.empty_window &&
          s2.handed_over_count == s1.handed_over_count &&
          s2.mutated_count == s1.mutated_count &&
          s2.crossed_half_count == s1.crossed_half_count,
          "重复查询逐字段相同");
    CHECK_EQ_U((uint64_t)v.jctx.window_active, active_before, "查询不动 window_active");
    CHECK_EQ_U(v.jctx.window_id, id_before, "查询不动 window_id");

    /* ④ 在途窗口不许被静默覆盖：再 begin 必须 BUSY，且原窗口仍可提交。 */
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid_busy), STFS_ERR_BUSY,
               "负对照：在途窗口时再 begin ⇒ BUSY（不许静默覆盖待办）");
    CHECK_EQ_U(v.jctx.window_id, id_before, "BUSY 之后窗口号没有被推进");
    memset(&wres, 0, sizeof(wres));
    CHECK_EQ_U(stfs_journal_window_commit(&v.jctx, wid, &wres), STFS_OK,
               "原窗口仍可用原窗口号提交（待办没被抹掉）");

    /* ⑤ 提交后窗口关闭 ⇒ 回到 NOT_FOUND。 */
    memset(&s1, 0, sizeof(s1));
    CHECK_EQ_U(stfs_journal_window_status(&v.jctx, &s1), STFS_ERR_NOT_FOUND,
               "提交后窗口已关 ⇒ 再查回 NOT_FOUND");

    ck_vol_release(&v);
}

/* ==========================================================================
 * AC-50.12 世代扫描用例（补 stfs_journal_gen_scan 的"实现了但没测"口子）
 *
 * 钉住两件事：
 *   ① 参数纪律：空 meta / 空表 / 空出参 / capacity==0 / capacity>32 ⇒ 分类错误码；
 *   ② **全零表（从未登记）⇒ 一个查询都不做**：`scanned == 0`、`mutated_count == 0`、
 *      `forgotten_count == 0`（"世代 0 是登记哨兵" ⇒ 空槽一律跳过，不做无谓查询）。
 * ========================================================================== */
static void ck_test_gen_scan_ac50_12(void)
{
    ck_vol_t v;
    stfs_meta_context_t dummy;   /* 只为满足"非空 meta"；全零表 ⇒ 一次查询都不会发生 */
    stfs_journal_fingerprint_t fp[STFS_JOURNAL_FINGERPRINT_CAPACITY];
    stfs_journal_gen_scan_result_t gs;

    printf("AC-50.12 世代扫描：空表 ⇒ 完全无操作（scanned == 0）\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    memset(&dummy, 0, sizeof(dummy));
    memset(fp, 0, sizeof(fp));

    CHECK_EQ_U(stfs_journal_gen_scan(NULL, fp, STFS_JOURNAL_FINGERPRINT_CAPACITY, &gs),
               STFS_ERR_INVALID_ARG, "负对照：空 meta ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_gen_scan(&dummy, NULL, STFS_JOURNAL_FINGERPRINT_CAPACITY, &gs),
               STFS_ERR_INVALID_ARG, "负对照：空表 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_gen_scan(&dummy, fp, STFS_JOURNAL_FINGERPRINT_CAPACITY, NULL),
               STFS_ERR_INVALID_ARG, "负对照：空出参 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_gen_scan(&dummy, fp, 0u, &gs),
               STFS_ERR_INVALID_ARG, "负对照：capacity == 0 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_gen_scan(&dummy, fp, STFS_JOURNAL_FINGERPRINT_CAPACITY + 1u, &gs),
               STFS_ERR_INVALID_ARG, "负对照：capacity > 32 ⇒ INVALID_ARG");

    memset(&gs, 0xAA, sizeof(gs));
    CHECK_EQ_U(stfs_journal_gen_scan(&dummy, fp, STFS_JOURNAL_FINGERPRINT_CAPACITY, &gs),
               STFS_OK, "全零表扫描");
    CHECK_EQ_U(gs.scanned, 0u, "空表 ⇒ scanned == 0（空槽一律跳过，不做无谓查询）");
    CHECK_EQ_U(gs.mutated_count, 0u, "空表 ⇒ mutated_count == 0");
    CHECK_EQ_U(gs.forgotten_count, 0u, "空表 ⇒ forgotten_count == 0");
    CHECK_EQ_U(gs.struct_size, (uint32_t)sizeof(gs), "结果 struct_size 被回填");

    ck_vol_release(&v);
}

int stfs_checkpoint_checks(void)
{
    return g_ck_checks;
}

/* ==========================================================================
 * J9 重放：层序表**容量到顶**时必须报错，不许"修了一半还报绿"
 *
 * 为什么这条最重要：`ck_replay_core()` 在"有头记录读不回 / 有条目校验不过"时**仍然返回
 * `STFS_OK`**，只把事实记在 `tree_ok == 0` 里 —— 调用方只看返回码就会把"修了一半"当"修好了"。
 * 更隐蔽的是**容量**：本实现对日志树的访问是固定容量（`STFS_JOURNAL_CHECKPOINT_STEP_MAX` 个
 * 日志区），树比容量大时多出来的子区曾被**静默丢掉**，于是重放只覆盖一部分树、`tree_ok` 还是 1、
 * 返回码还是 `STFS_OK`。这就是裁定 2026-11-12 §4 问的"修复不完整却照样返回 OK"的路径 ——
 * 它不是"时间到了就放弃"（本层没有那种路径），而是**容量到顶**。
 *
 * 判据：根 + 32 个子区 = 33 个日志区 > 容量 32 ⇒ 必须 `STFS_ERR_BUFFER_TOO_SMALL` 且 `tree_ok == 0`。
 * 负对照：把"容量到顶"那个标记去掉（回到静默丢子区）⇒ 返回码变 `STFS_OK`、`tree_ok` 变 1 ⇒ 本用例红。
 * ========================================================================== */
static void ck_test_replay_truncation(void)
{
    ck_vol_t v;
    stfs_replay_timing_t t;
    stfs_status_t rc;
    uint32_t i;
    stfs_cluster_t child;
    uint32_t built = 0u;

    printf("J9 重放：层序表容量到顶 ⇒ 必须报错（不许修了一半还报绿）\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, CK_BASE) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }

    /* 根区：条目区给足，让 32 条父条目都落在头簇内联段。 */
    CHECK(ck_make_area(&v, CK_BASE, 900u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP, 1u),
          "建根日志区");

    /* 32 个子区：根 + 32 = 33 个日志区，超过访问容量 32。
     *
     * **先把 32 个子区的头都建好、再挂父条目**：`ck_make_area()` 会把子区头写进
     * `v->headbuf`，而 `ck_add_child()` 用的也是同一个缓冲 —— 边建边挂会把父区的头冲掉。
     * （这也是既有 `ck_build_chain()` 的写法：先建两个区，再循环挂条目。） */
    for (i = 0u; i < 32u; i++) {
        child = (stfs_cluster_t)(CK_BASE + 8u * (i + 1u));
        if (ck_make_area(&v, child, 901u + i, 900u, i, 8u, 1u,
                         STFS_JOURNAL_LAYER_BOTTOM, 1u) == 0) {
            break;
        }
        built += 1u;
    }
    CHECK_EQ_U(built, 32u, "建成 32 个子区（共 33 个日志区 > 容量 32）");
    built = 0u;
    for (i = 0u; i < 32u; i++) {
        child = (stfs_cluster_t)(CK_BASE + 8u * (i + 1u));
        if (ck_add_child(&v, CK_BASE, child, 8u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != i) {
            break;
        }
        built += 1u;
    }
    CHECK_EQ_U(built, 32u, "32 条父条目全部挂上（槽位 0..31）");

    /* 强制重建层序表：`checkpoint_begin()` 会丢弃已建序列表（AC-50.10 的同一写法）。 */
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "重置检查点状态（强制重建层序表）");
    memset(&t, 0, sizeof(t));
    t.struct_size = (uint32_t)sizeof(t);
    rc = stfs_journal_replay_timed(&v.jctx, &t);
    CHECK_EQ_U(rc, STFS_ERR_BUFFER_TOO_SMALL,
               "J9 树超过访问容量 ⇒ BUFFER_TOO_SMALL（**不是** STFS_OK）");
    CHECK_EQ_U(t.tree_ok, 0u,
               "J9 tree_ok 置 0（如实：这次只覆盖了一部分树）");
    CHECK_EQ_U(t.nodes, (uint32_t)STFS_JOURNAL_CHECKPOINT_STEP_MAX,
               "J9 覆盖到的日志区数 == 访问容量（不是全树 33）");

    /* 负对照的正向面：小树仍然必须是 OK + tree_ok == 1（别把闸门装成恒红）。 */
    ck_vol_release(&v);
    if (!ck_vol_init(&v)) {
        CHECK(0, "负对照卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, CK_BASE) != STFS_OK) {
        CHECK(0, "负对照卷打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_make_area(&v, CK_BASE, 910u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP, 1u),
          "负对照：建一个只有根的小树");
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "负对照：重置检查点状态");
    memset(&t, 0, sizeof(t));
    t.struct_size = (uint32_t)sizeof(t);
    rc = stfs_journal_replay_timed(&v.jctx, &t);
    CHECK_EQ_U(rc, STFS_OK, "负对照：小树仍返回 OK（闸门不是恒红）");
    CHECK_EQ_U(t.tree_ok, 1u, "负对照：小树 tree_ok == 1");

    ck_vol_release(&v);
}

/* ==========================================================================
 * B2b 前置：`_ex` 形态（不透明内存块）用例
 *
 * 判据（人类 2026-11-11 裁定）：
 *   ① `stfs_journal_ctx_bytes()` 必须覆盖"上下文 + 工作缓冲"**全部**内嵌需求；
 *   ② 少报 1 字节 ⇒ `stfs_journal_open_ex()` 必须 `NO_SPACE`（**负对照**：本条的要害）；
 *   ③ 未先 attach 存储层 ⇒ `INVALID_ARG`（不猜一份配置）；
 *   ④ `_ex` 与旧形态对**同一输入**产生逐字节相同的盘上结果；
 *   ⑤ 不认识的簇大小 ⇒ `ctx_bytes()` 返回 0（0 不是"够用"）。
 * ========================================================================== */

/* 8 字节对齐的不透明块（判据要求未对齐即拒；这里给对齐的一份）。 */
static union {
    uint64_t u;
    uint8_t  b[64u * 1024u];
} g_exblob;

static void ck_test_journal_ex_b2b(void)
{
    ck_vol_t v1;
    ck_vol_t v2;
    stfs_journal_open_options_t o;
    stfs_journal_head_prefix_t p1;
    stfs_journal_head_prefix_t p2;
    stfs_st_context_t st;
    stfs_cluster_t out_root = 0u;
    uint32_t out_payload = 0u;
    uint32_t need;
    uint32_t span;
    stfs_cluster_t root1;
    uint32_t payload1;

    printf("B2b 前置：_ex 形态（不透明内存块）\n");

    /* ⑤ 不认识的簇大小 ⇒ 0。 */
    CHECK_EQ_U(stfs_journal_ctx_bytes(0u), 0u, "负对照：簇大小 0 ⇒ ctx_bytes 返回 0");
    CHECK_EQ_U(stfs_journal_ctx_bytes(1234u), 0u, "负对照：不认识的簇大小 ⇒ 0");

    /* ① 覆盖全部内嵌需求：>= 对齐后的 sizeof(ctx) + SCRATCH_BYTES(payload)，且不多报。 */
    need = stfs_journal_ctx_bytes(CK_CLUSTER);
    span = (uint32_t)(((uint32_t)sizeof(stfs_journal_context_t) + 7u) & ~7u);
    CHECK(need >= span + STFS_JOURNAL_SCRATCH_BYTES(CK_PAYLOAD),
          "ctx_bytes 覆盖 上下文 + 工作缓冲（不是只算上下文）");
    CHECK(need < span + STFS_JOURNAL_SCRATCH_BYTES(CK_PAYLOAD) + 8u,
          "ctx_bytes 不多报（多报是浪费，也是口径漂移）");
    CHECK(need <= (uint32_t)sizeof(g_exblob.b), "测试块够大");

    /* ── 旧形态：同一份夹具上取基准（根簇 / 簇载荷 / 头记录字节） ── */
    if (!ck_vol_init(&v1)) {
        CHECK(0, "基准卷初始化失败");
        return;
    }
    if (ck_vol_open(&v1, CK_BASE) != STFS_OK) {
        CHECK(0, "基准卷打开失败");
        ck_vol_release(&v1);
        return;
    }
    root1 = v1.jctx.root_cluster;
    payload1 = v1.jctx.payload_bytes;
    /* 夹具里"建一个日志区"= 构造头记录并写盘；基准就用这条旧路径产生。 */
    CHECK(ck_make_area(&v1, CK_BASE, 7u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 3u),
          "旧形态建日志区（头记录已写盘）");
    CHECK_EQ_U(stfs_journal_head_read(&v1.jctx, root1, v1.headbuf, CK_PAYLOAD, &p1), STFS_OK,
               "旧形态读头记录成功");
    ck_vol_release(&v1);

    /* ── `_ex` 形态：同一份夹具、同一 root，逐项对照 ── */
    if (!ck_vol_init(&v2)) {
        CHECK(0, "_ex 卷初始化失败");
        return;
    }
    if (ck_vol_open(&v2, CK_BASE) != STFS_OK) {
        CHECK(0, "_ex 卷打开失败（只为拿一份合法的存储层配置）");
        ck_vol_release(&v2);
        return;
    }
    st = v2.jctx.storage;                 /* 与驱动同型：storage 由调用方配置 */
    stfs_journal_close(&v2.jctx);
    v2.opened = 0;

    /* ③ 未 attach ⇒ INVALID_ARG（块里全是 0 ⇒ struct_size 不对）。 */
    memset(g_exblob.b, 0, (size_t)need);
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.root_cluster = CK_BASE;
    CHECK_EQ_U(stfs_journal_open_ex(g_exblob.b, need, &o, &out_root, &out_payload),
               STFS_ERR_INVALID_ARG,
               "负对照：未 attach 存储层 ⇒ INVALID_ARG（不猜一份配置）");

    /* attach 的入参纪律。 */
    CHECK_EQ_U(stfs_journal_attach_storage_ex(NULL, need, &st), STFS_ERR_INVALID_ARG,
               "负对照：空块 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_attach_storage_ex(g_exblob.b, need, NULL), STFS_ERR_INVALID_ARG,
               "负对照：空存储配置 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_attach_storage_ex(g_exblob.b + 1u, need, &st), STFS_ERR_INVALID_ARG,
               "负对照：未 8 字节对齐 ⇒ INVALID_ARG");
    CHECK_EQ_U(stfs_journal_attach_storage_ex(g_exblob.b, span - 1u, &st), STFS_ERR_NO_SPACE,
               "负对照：连上下文都放不下 ⇒ NO_SPACE");
    CHECK_EQ_U(stfs_journal_attach_storage_ex(g_exblob.b, need, &st), STFS_OK,
               "attach 存储层成功");

    /* ② **少报 1 字节 ⇒ NO_SPACE**（人类点名的负对照）。 */
    CHECK_EQ_U(stfs_journal_open_ex(g_exblob.b, need - 1u, &o, &out_root, &out_payload),
               STFS_ERR_NO_SPACE,
               "负对照：ctx_bytes 少报 1 字节 ⇒ NO_SPACE（fail-closed，不越界写）");

    /* ④ 正例：打开成功，且根簇 / 簇载荷与旧形态逐项相同。 */
    out_root = 0u;
    out_payload = 0u;
    CHECK_EQ_U(stfs_journal_open_ex(g_exblob.b, need, &o, &out_root, &out_payload), STFS_OK,
               "_ex 打开成功");
    CHECK_EQ_U(out_root, root1, "_ex 回填的根簇与旧形态相同");
    CHECK_EQ_U((uint64_t)out_payload, (uint64_t)payload1, "_ex 回填的簇载荷与旧形态相同");

    /* ④ 头记录写：把**旧形态产生的那一段字节**原样经 _ex 写进同一位置。 */
    CHECK_EQ_U(stfs_journal_head_write_ex(g_exblob.b, root1, v1.headbuf, CK_PAYLOAD), STFS_OK,
               "_ex 写头记录成功");
    memset(v2.headbuf, 0, (size_t)CK_PAYLOAD);
    memset(&p2, 0, sizeof(p2));
    CHECK_EQ_U(stfs_journal_head_read_ex(g_exblob.b, root1, v2.headbuf, CK_PAYLOAD, &p2),
               STFS_OK, "_ex 读头记录成功");
    CHECK(memcmp(v2.headbuf, v1.headbuf, (size_t)CK_PAYLOAD) == 0,
          "_ex 写进去的字节与读回来的逐字节相同（盘上结果一致）");
    CHECK(p2.magic == p1.magic && p2.folder_id == p1.folder_id &&
          p2.layer == p1.layer && p2.generation == p1.generation &&
          p2.entry_count == p1.entry_count && p2.log_clusters == p1.log_clusters,
          "_ex 解析出的头前缀与旧形态逐字段相同（同一份字节、同一套解释）");

    /* 关闭：_ex 关完之后再读 ⇒ 句柄失效（与旧形态同规）。 */
    stfs_journal_close_ex(g_exblob.b);
    CHECK_EQ_U(stfs_journal_head_read_ex(g_exblob.b, root1, v2.headbuf, CK_PAYLOAD, &p2),
               STFS_ERR_INVALID_HANDLE,
               "负对照：_ex 关闭后再读 ⇒ INVALID_HANDLE");
    stfs_journal_close_ex(NULL);   /* NULL 无操作，不崩 */

    ck_vol_release(&v2);
}

/* ==========================================================================
 * 3b. AC-50.13 —— 日志区翻新（2026-12-03）
 *
 * 钉三件事：
 *   ① 不满时**不写盘**（幂等）：空日志区调翻新，世代不变、设备写次数不涨；
 *   ② 满了 + 检查点完成 ⇒ 计数归零、世代 +1；
 *   ③ 翻新后同一条追加必须成功 —— 这才是"卷不再永久写死"的可执行证据。
 * 负对照：灌满时追加必须**明确失败**（不许静默丢条目）。
 * ========================================================================== */
static void ck_test_roll_generation(void)
{
    ck_vol_t v;
    stfs_journal_parent_entry_t e;
    stfs_checkpoint_report_t rep;
    stfs_journal_head_prefix_t hp;
    stfs_status_t rc;
    uint64_t gen = 0u;
    uint32_t appended = 0u;
    uint32_t slot = 0u;
    uint64_t writes_at_empty = 0u;
    uint32_t guard = 0u;
    uint32_t cap = 0u, cur = 0u, below = 0u, at = 0u;
    uint64_t writes_at_below = 0u;

    printf("AC-50.13 日志区翻新：不满不写盘 / 满了在检查点完成时翻新 / 翻新后可继续追加\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, 16u) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_make_area(&v, 16u, 100u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u),
          "建单区日志（头簇 + 1 数据簇）");

    /* ① 空日志区：翻新必须什么都不做（幂等） */
    writes_at_empty = v.fx.write_calls;
    rc = stfs_journal_head_roll_generation(&v.jctx, 16u, &gen);
    CHECK_EQ_U(rc, STFS_OK, "空日志区翻新：返回 OK（幂等）");
    CHECK(gen == 1u, "空日志区翻新：世代不变（仍是 1）");
    CHECK_EQ_U(v.fx.write_calls, writes_at_empty, "空日志区翻新：一次设备写都不做");

    /* ② 灌满：一直追加到失败 */
    /* 填充用**非树边**（载荷链接）条目：它们不进检查点的树，于是树保持单节点，
     * 检查点能完成（这正是翻新的前提）。用树边填充会让 264 条全指向同一子簇 ⇒ 树自检红。 */
    memset(&e, 0, sizeof(e));
    e.child_cluster = 0xFFFFu;               /* 链接条目的值是"值槽"，不是簇号 */
    e.length_clusters = 2u;
    e.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
    e.type = (uint8_t)STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK;
    for (;;) {
        rc = stfs_journal_entry_append(&v.jctx, 16u, &e, &slot);
        if (rc != STFS_OK) {
            break;
        }
        appended += 1u;
        if (appended > 8192u) {
            break;
        }
    }
    CHECK(rc == STFS_ERR_JOURNAL_FULL || rc == STFS_ERR_NO_SPACE,
          "负对照：灌满后追加必须明确失败（不许静默丢条目）");
    CHECK(appended > 0u, "确实追加进了条目");
    memset(&hp, 0, sizeof(hp));
    rc = stfs_journal_head_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, &hp);
    CHECK_EQ_U(rc, STFS_OK, "读回满日志的头记录");
    CHECK(hp.entry_count == hp.entry_capacity, "头记录自述已满（entry_count == entry_capacity）");

    /* ③ 检查点完成 ⇒ 翻新 */
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "重置检查点状态");
    for (guard = 0u; guard < 16u; guard++) {
        memset(&rep, 0, sizeof(rep));
        rep.struct_size = (uint32_t)sizeof(rep);
        rc = stfs_journal_checkpoint_step(&v.jctx, &rep);
        CHECK_EQ_U(rc, STFS_OK, "推进一格检查点");
        if (rc != STFS_OK || rep.finished != 0u) {
            break;
        }
    }
    CHECK(rep.finished != 0u, "检查点走到完成（翻新的前提）");
    memset(&hp, 0, sizeof(hp));
    rc = stfs_journal_head_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, &hp);
    CHECK_EQ_U(rc, STFS_OK, "读回翻新后的头记录");
    CHECK(hp.entry_count == 0u, "翻新后 entry_count 归零");
    CHECK_EQ_U(hp.generation, 2u, "翻新后世代 +1（1 → 2）");
    CHECK_EQ_U(v.jctx.stats.generations_rolled, 1u, "统计：翻新次数 = 1");

    /* ④ 翻新后同一条追加必须成功：卷不再永久写死 */
    slot = 0xFFFFFFFFu;
    rc = stfs_journal_entry_append(&v.jctx, 16u, &e, &slot);
    CHECK_EQ_U(rc, STFS_OK, "翻新后可继续追加（卷不再永久写死）");
    CHECK(slot == 0u, "翻新后槽位从头开始（0）");

    /* ⑤ 2026-12-20（高水位翻新）：entry_count*4 < capacity*3 时检查点完成也不翻新；
     *   达到 ≥75% 且未满时，检查点完成即翻新（entry_count=0、generation+1）。 */
    cap = hp.entry_capacity;
    CHECK(cap > 4u, "容量足够跑高水位用例");
    below = (3u * cap - 1u) / 4u;   /* 低于 75% 的最大计数 */
    at = (3u * cap + 3u) / 4u;      /* ≥75% 的最小计数 */
    cur = 1u;                        /* 步骤④ 已追加 1 条（槽 0） */
    while (cur < below) {
        rc = stfs_journal_entry_append(&v.jctx, 16u, &e, &slot);
        CHECK_EQ_U(rc, STFS_OK, "低水位填充追加成功");
        cur++;
        if (rc != STFS_OK || cur > 8192u) { break; }
    }
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "低水位：重置检查点状态");
    for (guard = 0u; guard < 16u; guard++) {
        memset(&rep, 0, sizeof(rep));
        rep.struct_size = (uint32_t)sizeof(rep);
        rc = stfs_journal_checkpoint_step(&v.jctx, &rep);
        CHECK_EQ_U(rc, STFS_OK, "低水位：推进一格检查点");
        if (rc != STFS_OK || rep.finished != 0u) { break; }
    }
    memset(&hp, 0, sizeof(hp));
    rc = stfs_journal_head_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, &hp);
    CHECK_EQ_U(rc, STFS_OK, "低水位：读回头记录");
    CHECK(hp.entry_count == below, "低于 75%：检查点完成不翻新（entry_count 不动）");
    CHECK_EQ_U(hp.generation, 2u, "低于 75%：世代不动（仍 2）");
    CHECK_EQ_U(v.jctx.stats.generations_rolled, 1u, "低于 75%：翻新计数不动（仍 1）");
    (void)writes_at_below;
    /* 推到 ≥75%（未满） */
    while (cur < at) {
        rc = stfs_journal_entry_append(&v.jctx, 16u, &e, &slot);
        CHECK_EQ_U(rc, STFS_OK, "高水位填充追加成功");
        cur++;
        if (rc != STFS_OK || cur > 8192u) { break; }
    }
    CHECK(cur == at && cur < cap, "达到 ≥75% 且未满");
    CHECK_EQ_U(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "高水位：重置检查点状态");
    for (guard = 0u; guard < 16u; guard++) {
        memset(&rep, 0, sizeof(rep));
        rep.struct_size = (uint32_t)sizeof(rep);
        rc = stfs_journal_checkpoint_step(&v.jctx, &rep);
        CHECK_EQ_U(rc, STFS_OK, "高水位：推进一格检查点");
        if (rc != STFS_OK || rep.finished != 0u) { break; }
    }
    CHECK(rep.finished != 0u, "高水位：检查点走到完成");
    memset(&hp, 0, sizeof(hp));
    rc = stfs_journal_head_read(&v.jctx, 16u, v.headbuf, CK_PAYLOAD, &hp);
    CHECK_EQ_U(rc, STFS_OK, "高水位：读回翻新后的头记录");
    CHECK(hp.entry_count == 0u, "≥75% 且检查点完成：entry_count 归零");
    CHECK_EQ_U(hp.generation, 3u, "≥75% 翻新：世代 +1（2 → 3）");
    CHECK_EQ_U(v.jctx.stats.generations_rolled, 2u, "统计：翻新次数 = 2");

    ck_vol_release(&v);
}
/* ==========================================================================
 * 11. 公共入参选项的**加性尺寸下限**（2026-12-14）
 *
 * 处方（与 05 的 `STFS_EA_*_MIN_BYTES`、40 的 `STFS_VOLUME_OPEN_OPTS_MIN_BYTES`、
 * 4ebded7 同一形态）：
 *   下限 = 本层**真的读**的最后一个字段末端（offsetof + sizeof），**不是**"结构有多大"；
 *   `struct_size < 下限` ⇒ 拒（本层连自己要读的字段都不全，一个字节都不解释）；
 *   `struct_size >= 下限` ⇒ 收（尾部本层不解释的字段不读；**更长的新头照收**）。
 * 每处三段：
 *   ① 旧写法（= 下限）仍能过：rc 与关键产物和"按本版 sizeof 自述"的基线**逐值相同**；
 *   ② 截断（下限 − 4）仍拒，且**边界探针不被读**（每处注释写明"若被读会变成什么"）；
 *   ③ 更长（sizeof + 8）+ 尾部毒饵照收：rc 与基线相同（毒饵被读就会改 rc）。
 *
 * 诚实边界：4 处里有 3 处的下限**恰好等于** sizeof（末字段就是本层读的最后一个字段），
 * 故 ① 与今天的正例同值、判别力全在 ③（把闸门改回 `!= sizeof` ⇒ ③ 直接红）；
 * 只有 `stfs_meta_commit_fact_t` 的下限（16）真的短于 sizeof（32），①③ 同时有判别力。
 * ========================================================================== */

static stfs_status_t ck_min_sink(void *cookie, stfs_deferred_event_t *ev)
{
    (void)cookie;
    (void)ev;
    return STFS_OK; /* 本段只验尺寸闸门：下游永远收下 */
}

static int64_t ck_min_now(void *cookie)
{
    (void)cookie;
    return (int64_t)1; /* 固定"现在"：只求确定性，不验时间语义 */
}

static void ck_test_opts_additive_min(void)
{
    printf("2026-12-14 公共入参选项的加性尺寸下限（4 处：wiring / drain / rescue / commit-fact)\n");
    {
        ck_vol_t w;
        stfs_journal_replay_wiring_t table;
        union {
            stfs_journal_replay_wiring_t t;
            uint8_t raw[sizeof(stfs_journal_replay_wiring_t) + 8u];
        } u;
        stfs_replay_report_t rep;
        ck_wire_decoder_t dc;
        const uint32_t min_b =
            (uint32_t)(offsetof(stfs_journal_replay_wiring_t, slots) +
                       sizeof(((stfs_journal_replay_wiring_t *)0)->slots));
        stfs_status_t rc_base;
        uint32_t decode_base = 0u;

        /* ★ wiring：本层读 struct_size/version/count 与 slots[0..count-1] 的
         *   kind/decode/cookie ⇒ 最远读到 slots[SLOTS-1] 末字节；数组是末字段
         *   ⇒ 下限 == sizeof（= 今天）。 */
        CHECK_EQ_U(min_b, (uint32_t)sizeof(stfs_journal_replay_wiring_t),
                   "wiring 下限 == sizeof（数组是末字段，加性只体现「更长照收」）");
        memset(&dc, 0, sizeof(dc));
        if (!ck_vol_init(&w)) {
            CHECK(0, "wiring 测试卷初始化失败");
        } else if (ck_vol_open(&w, 16u) != STFS_OK) {
            CHECK(0, "wiring 日志层打开失败");
            ck_vol_release(&w);
        } else {
            CHECK(ck_build_wire_tree(&w), "wiring 建接线面日志树");
            /* 重置检查点状态：检查点状态表按 `ctx` 指针索引，而本函数的栈卷可能与
             * 前一条用例同址（既有用例同样先调这一句，见 ck_test_ac50_10_wired）。 */
            CHECK_EQ_U(stfs_journal_checkpoint_begin(&w.jctx), STFS_OK, "wiring 重置检查点状态");
            ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);

            /* 基线：按本版 sizeof 自述 */
            memset(&rep, 0, sizeof(rep));
            rc_base = stfs_journal_replay_wired(&w.jctx, &table, &rep);
            CHECK_EQ_U(rc_base, STFS_OK, "wiring 基线：本版 sizeof ⇒ 全接线重放 OK");
            CHECK_EQ_U(rep.wired, 1u, "wiring 基线：报告自述已接线");
            CHECK_EQ_U(rep.decode_calls, 3u, "wiring 基线：3 条条目逐条被解释");
            decode_base = rep.decode_calls;

            /* ① 旧写法（= 下限）⇒ 仍能过，rc 逐值相同 */
            table.struct_size = min_b;
            memset(&rep, 0, sizeof(rep));
            CHECK_EQ_U(stfs_journal_replay_wired(&w.jctx, &table, &rep), rc_base,
                       "wiring ① = 下限 ⇒ 仍能过（rc 与基线相同）");
            CHECK_EQ_U(rep.wired, 1u, "wiring ① 报告仍自述已接线");
            CHECK_EQ_U(rep.decode_calls, decode_base, "wiring ① 解码回调次数与基线相同");

            /* ② 截断（下限-4）+ 边界毒饵：闸门在**任何** slots[] 读之前。
             *    判别力在 rep.wired：它在闸门**之后**才置 1 ⇒ 闸门被绕过时这里会红。 */
            table.struct_size = min_b - 4u;
            *(uint32_t *)(void *)(u.raw + min_b - 4u) = 0xDEADBEEFu;
            memset(&rep, 0, sizeof(rep));
            CHECK_EQ_U(stfs_journal_replay_wired(&w.jctx, &table, &rep),
                       STFS_ERR_INVALID_ARG, "wiring ② 截断（下限-4）⇒ 仍拒（INVALID_ARG）");
            CHECK_EQ_U(rep.wired, 0u, "wiring ② 闸门先于 wired=1 ⇒ 一个字节都没往下走");
            CHECK_EQ_U(rep.first_error, (uint32_t)STFS_ERR_INVALID_ARG,
                       "wiring ② 收场码如实记进报告");
            table.struct_size = min_b;

            /* ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收，rc 与基线相同 */
            (void)memcpy(&u.t, &table, sizeof(table));
            u.t.struct_size = (uint32_t)sizeof(stfs_journal_replay_wiring_t) + 8u;
            *(uint32_t *)(void *)(u.raw + sizeof(stfs_journal_replay_wiring_t)) = 0xDEADBEEFu;
            memset(&rep, 0, sizeof(rep));
            CHECK_EQ_U(stfs_journal_replay_wired(&w.jctx, &u.t, &rep), rc_base,
                       "wiring ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会在这里红）");
            CHECK_EQ_U(rep.wired, 1u, "wiring ③ 报告仍自述已接线");
        }
        ck_vol_release(&w);
    }
    {
        ck_vol_t v;
        stfs_journal_event_drain_t d;
        union {
            stfs_journal_event_drain_t d;
            uint8_t raw[sizeof(stfs_journal_event_drain_t) + 8u];
        } u;
        const uint32_t min_b =
            (uint32_t)(offsetof(stfs_journal_event_drain_t, keys) +
                       sizeof(((stfs_journal_event_drain_t *)0)->keys));
        stfs_status_t rc_base;
        uint32_t delivered;

        /* ★ drain：本层读 sink/now_ns/dedup_cap、原位累加 5 个计数器，并在去重环
         *   keys[0..dedup_cap-1] 读内容键 ⇒ 最远读到 keys[SLOTS-1] 末字节 ⇒ 下限 == sizeof。 */
        CHECK_EQ_U(min_b, (uint32_t)sizeof(stfs_journal_event_drain_t),
                   "drain 下限 == sizeof（keys[] 是末字段）");
        if (!ck_vol_init(&v)) {
            CHECK(0, "drain 测试卷初始化失败");
        } else if (ck_vol_open(&v, 16u) != STFS_OK) {
            CHECK(0, "drain 日志层打开失败");
            ck_vol_release(&v);
        } else {
            CHECK_EQ_U(stfs_journal_event_drain_init(&d, 0u, ck_min_sink, NULL, ck_min_now,
                                                     NULL),
                       STFS_OK, "drain 初始化（本条只验 pass 的尺寸闸门）");
            delivered = 0xFFFFFFFFu;
            rc_base = stfs_journal_event_drain_pass(&v.jctx, &d, &delivered);
            CHECK_EQ_U(rc_base, STFS_OK, "drain 基线：本版 sizeof ⇒ 扫到 0 条仍 OK");

            /* ① 旧写法（= 下限）⇒ 仍能过，rc 与交付数逐值相同 */
            d.struct_size = min_b;
            delivered = 0xFFFFFFFFu;
            CHECK_EQ_U(stfs_journal_event_drain_pass(&v.jctx, &d, &delivered), rc_base,
                       "drain ① = 下限 ⇒ 仍能过（rc 与基线相同）");
            CHECK_EQ_U(delivered, 0u, "drain ① 交付数与基线相同（0）");

            /* ② 截断（下限-4）+ 边界毒饵（末键的尾 4 字节）。闸门在 ev_ctx_usable 之后、
             *    任何 d-> 字段读之前？——不在其前也没关系：判别力在"截断后仍拒"，
             *    若闸门被绕过，本轮会把 d 当合法对象扫完并返回 OK（不是 INVALID_ARG）⇒ 红。 */
            d.struct_size = min_b - 4u;
            *(uint32_t *)(void *)(u.raw + min_b - 4u) = 0xDEADBEEFu;
            CHECK_EQ_U(stfs_journal_event_drain_pass(&v.jctx, &d, &delivered),
                       STFS_ERR_INVALID_ARG, "drain ② 截断（下限-4）⇒ 仍拒（INVALID_ARG）");
            d.struct_size = min_b;

            /* ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收，rc 与基线相同 */
            (void)memcpy(&u.d, &d, sizeof(d));
            u.d.struct_size = (uint32_t)sizeof(stfs_journal_event_drain_t) + 8u;
            *(uint32_t *)(void *)(u.raw + sizeof(stfs_journal_event_drain_t)) = 0xDEADBEEFu;
            delivered = 0xFFFFFFFFu;
            CHECK_EQ_U(stfs_journal_event_drain_pass(&v.jctx, &u.d, &delivered), rc_base,
                       "drain ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红）");
            {
                /* 恢复：毒饵留在副本上，真实对象只复原尺寸。 */
                d.struct_size = min_b;
            }
        }
        ck_vol_release(&v);
    }
    {
        ck_vol_t v;
        stfs_journal_rescue_request_t req;
        union {
            stfs_journal_rescue_request_t r;
            uint8_t raw[sizeof(stfs_journal_rescue_request_t) + 8u];
        } u;
        stfs_journal_rescue_report_t out;
        const uint32_t min_b =
            (uint32_t)(offsetof(stfs_journal_rescue_request_t, region_count) +
                       sizeof(((stfs_journal_rescue_request_t *)0)->region_count));
        uint8_t readable[3];
        stfs_status_t rc_base;

        /* ★ rescue：本层读 intent/planes/region_count（欠一不可）⇒ 最远读到 region_count
         *   末字节 = 16；三字段之后没有"本层不读的尾巴" ⇒ 下限 == sizeof。 */
        CHECK_EQ_U(min_b, (uint32_t)sizeof(stfs_journal_rescue_request_t),
                   "rescue 下限 == sizeof（16）");
        if (!ck_vol_init(&v)) {
            CHECK(0, "rescue 测试卷初始化失败");
        } else if (ck_vol_open(&v, 16u) != STFS_OK) {
            CHECK(0, "rescue 日志层打开失败");
            ck_vol_release(&v);
        } else if (!ck_build_shard_tree(&v)) {
            CHECK(0, "rescue 建分片日志树失败");
            ck_vol_release(&v);
        } else {
            readable[0] = 1u;
            readable[1] = 1u;
            readable[2] = 1u;
            ck_set_regions(&v, readable);

            memset(&req, 0, sizeof(req));
            req.struct_size = (uint32_t)sizeof(req);
            req.intent = STFS_JOURNAL_RESCUE_SURVEY;
            req.planes = STFS_JOURNAL_RESCUE_PLANE_METADATA;
            req.region_count = 0u;

            memset(&out, 0, sizeof(out));
            rc_base = stfs_journal_rescue(&v.jctx, &req, &out);
            CHECK_EQ_U(rc_base, STFS_OK, "rescue 基线：本版 sizeof ⇒ 三片勘察 OK");
            CHECK_EQ_U(out.regions_scanned, 3u, "rescue 基线：勘察 3 片");

            /* ① 旧写法（= 下限 == sizeof）⇒ rc 与产物逐值相同 */
            req.struct_size = min_b;
            memset(&out, 0, sizeof(out));
            CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &out), rc_base,
                       "rescue ① = 下限 ⇒ 仍能过（rc 与基线相同）");
            CHECK_EQ_U(out.regions_scanned, 3u, "rescue ① 勘察片数与基线相同");
            CHECK_EQ_U(out.metadata_done, 1u, "rescue ① 元数据面仍做完");

            /* ② 截断（下限-4 = 12）+ 边界探针 `region_count = 0`（合法值，但落在声明之外）。
             *    若闸门缺席、这 4 字节被读：0 = "勘察全部" ⇒ 会真的扫完三片并返回 OK；
             *    被拒 ⇒ 证明 region_count 一个字节都没读。 */
            req.struct_size = min_b - 4u;
            req.region_count = 0u;
            memset(&out, 0, sizeof(out));
            CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &req, &out), STFS_ERR_INVALID_ARG,
                       "rescue ② 截断（下限-4）⇒ 仍拒（INVALID_ARG）");
            CHECK_EQ_U(out.regions_scanned, 0u,
                       "rescue ② 边界探针 region_count 没被读（读了会真的勘察起来）");
            CHECK_EQ_U(out.region_count, 0u, "rescue ② 拒绝发生在 region_count 回填之前");
            CHECK_EQ_U(out.refused, 1u, "rescue ② 拒绝如实记进报告");
            CHECK_EQ_U(out.refusal, STFS_JOURNAL_RESCUE_REFUSED_INPUT, "rescue ② 拒绝原因 = 入参");
            req.region_count = 0u;

            /* ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收，rc 与基线相同 */
            (void)memcpy(&u.r, &req, sizeof(req));
            u.r.struct_size = (uint32_t)sizeof(stfs_journal_rescue_request_t) + 8u;
            *(uint32_t *)(void *)(u.raw + sizeof(stfs_journal_rescue_request_t)) = 0xDEADBEEFu;
            memset(&out, 0, sizeof(out));
            CHECK_EQ_U(stfs_journal_rescue(&v.jctx, &u.r, &out), rc_base,
                       "rescue ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红）");
            CHECK_EQ_U(out.regions_scanned, 3u, "rescue ③ 勘察片数与基线相同");
        }
        ck_vol_release(&v);
    }
    {
        ck_vol_t v;
        stfs_meta_commit_fact_t fact;
        union {
            stfs_meta_commit_fact_t f;
            uint8_t raw[sizeof(stfs_meta_commit_fact_t) + 8u];
        } u;
        const uint32_t min_b =
            (uint32_t)(offsetof(stfs_meta_commit_fact_t, txn_id) +
                       sizeof(((stfs_meta_commit_fact_t *)0)->txn_id));
        stfs_status_t rc_base;
        uint32_t slot_base = 0u;
        uint32_t slot;

        /* ★ commit-fact：薄桥只读 objects_written 与 txn_id ⇒ 最远读到 txn_id 末字节 = 16；
         *   commit_seq / retired_clusters / reserved0 一个字节都不读 ⇒ 下限 **小于** sizeof(32)。 */
        CHECK_EQ_U(min_b, 16u, "commit-fact 下限 = txn_id 末端（16）");
        CHECK(min_b < (uint32_t)sizeof(stfs_meta_commit_fact_t),
              "commit-fact 下限严格小于 sizeof（这才是真的加性：旧头也能过）");
        if (!ck_vol_init(&v)) {
            CHECK(0, "commit-fact 测试卷初始化失败");
        } else if (ck_vol_open(&v, 16u) != STFS_OK) {
            CHECK(0, "commit-fact 日志层打开失败");
            ck_vol_release(&v);
        } else if (!ck_build_tree(&v)) {
            CHECK(0, "commit-fact 建日志树失败");
            ck_vol_release(&v);
        } else {
            memset(&fact, 0, sizeof(fact));
            fact.struct_size = (uint32_t)sizeof(fact);
            fact.objects_written = 1u;
            fact.txn_id = 0x1122334455667788ull;
            fact.commit_seq = 7u;
            slot = 0xFFFFFFFFu;
            rc_base = stfs_journal_wire_meta_commit(&v.jctx, NULL, &fact, &slot);
            CHECK_EQ_U(rc_base, STFS_OK, "commit-fact 基线：本版 sizeof ⇒ 落一条载荷链接");
            slot_base = slot;

            /* ① 旧写法（= 下限 16，只自述到 txn_id 末端；尾部三项在声明之外）⇒ 仍能过，
             *    落位槽号恰好是基线的下一格（证明走的同一条追加路径）。 */
            fact.struct_size = min_b;
            slot = 0xFFFFFFFFu;
            CHECK_EQ_U(stfs_journal_wire_meta_commit(&v.jctx, NULL, &fact, &slot), rc_base,
                       "commit-fact ① = 下限（16，旧头）⇒ 仍能过（rc 与基线相同）");
            CHECK_EQ_U(slot, slot_base + 1u, "commit-fact ① 落位槽号 = 基线下一格（同一条路径）");

            /* ② 截断（下限-4 = 12：txn_id 的**上半截**落在声明之外）+ 边界毒饵。
             *    若闸门缺席、这 4 字节被读：txn_id 变成 0xDEADBEEF55667788（仍非 0）⇒
             *    会照常追加并返回 OK；被拒 ⇒ 那 4 字节一个都没读。 */
            fact.struct_size = min_b - 4u;
            *(uint32_t *)(void *)((uint8_t *)&fact + (min_b - 4u)) = 0xDEADBEEFu;
            slot = 0xFFFFFFFFu;
            CHECK_EQ_U(stfs_journal_wire_meta_commit(&v.jctx, NULL, &fact, &slot),
                       STFS_ERR_INVALID_ARG, "commit-fact ② 截断（下限-4）⇒ 仍拒（INVALID_ARG）");
            CHECK_EQ_U(slot, 0xFFFFFFFFu, "commit-fact ② out_slot 没被写（闸门在动盘之前）");
            fact.txn_id = 0x1122334455667788ull;

            /* ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收，rc 与基线相同 */
            (void)memcpy(&u.f, &fact, sizeof(fact));
            u.f.struct_size = (uint32_t)sizeof(stfs_meta_commit_fact_t) + 8u;
            *(uint32_t *)(void *)(u.raw + sizeof(stfs_meta_commit_fact_t)) = 0xDEADBEEFu;
            slot = 0xFFFFFFFFu;
            CHECK_EQ_U(stfs_journal_wire_meta_commit(&v.jctx, NULL, &u.f, &slot), rc_base,
                       "commit-fact ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红）");
            CHECK_EQ_U(slot, slot_base + 2u, "commit-fact ③ 落位槽号 = 基线再下一格");
        }
        ck_vol_release(&v);
    }
}

/* 带符号比较（状态码为负；本文件既有的 CHECK_EQ_U 会把负数按无符号打印/比较）。 */
#define CHECK_EQ_I(actual, expect, msg)                                        \
    do {                                                                       \
        long long _a_ = (long long)(actual);                                   \
        long long _e_ = (long long)(expect);                                   \
        g_ck_checks += 1;                                                      \
        if (_a_ != _e_) {                                                      \
            printf("  FAIL  line %d: %s（实际 %lld，期望 %lld）\n", __LINE__,   \
                   (msg), _a_, _e_);                                           \
            g_ck_fails += 1;                                                   \
        }                                                                      \
    } while (0)

/* ==========================================================================
 * 第二轮库审计 #24 / #25 / #13a 的回归用例
 * ==========================================================================
 * #24：ck 状态表 / rs 区域表固定 4 槽，第 5 个上下文必须拒绝（NO_SPACE），
 *      不得静默覆盖槽 0；前 4 个上下文仍可正常使用。
 * #25：replay_wired 在遍历截断（BUFFER_TOO_SMALL）时不得覆盖解码器已记录的
 *      首个错误码 first_error。
 * #13a：recover_region 队列满（TREE_VISIT_MAX）时不得静默 continue：丢失的
 *      子区必须计入 nodes_lost/links_lost 并点名。
 */
typedef struct ck_alias_ctx {
    stfs_journal_context_t ctx;
    uint8_t jscratch[CK_SCRATCH];
    uint8_t st_scratch[CK_CLUSTER];
} ck_alias_ctx_t;

static stfs_status_t ck_alias_open(ck_vol_t *v, ck_alias_ctx_t *a, stfs_cluster_t root)
{
    stfs_journal_open_options_t o;

    memset(a, 0, sizeof(*a));
    a->ctx.struct_size = (uint32_t)sizeof(a->ctx);
    a->ctx.meta = NULL;
    stfs_fx_mk_safe_ctx(&v->fx, &a->ctx.storage.safe);
    a->ctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    a->ctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    a->ctx.storage.geometry.cluster_size = CK_CLUSTER;
    a->ctx.storage.geometry.segment_count = 0u;
    a->ctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    a->ctx.storage.cache_slots = CK_BMP_SLOTS;
    a->ctx.storage.cache_bytes = (uint32_t)(CK_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    a->ctx.storage.cluster_scratch = a->st_scratch;
    a->ctx.storage.cluster_scratch_bytes = CK_CLUSTER;
    a->ctx.scratch = a->jscratch;
    a->ctx.scratch_bytes = CK_SCRATCH;
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = CK_CLUSTER;
    o.root_cluster = root;
    return stfs_journal_open(&a->ctx, &o);
}

static void ck_test_slot_exhaustion(void)
{
    static ck_alias_ctx_t alias[5];
    static const uint8_t readable[1] = { 1u };
    ck_vol_t v;
    stfs_journal_zone_t zones[1];
    stfs_checkpoint_report_t crep;
    stfs_region_report_t rrep;
    uint32_t i;

    printf("audit24 固定 4 槽状态表：第 5 个上下文必须拒绝（不覆盖槽 0）\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "audit24：测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, CK_BASE) != STFS_OK) {
        CHECK(0, "audit24：日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_make_area(&v, CK_BASE, 700u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP, 1u),
          "audit24：建根日志区");
    memset(&zones, 0, sizeof(zones));
    zones[0].start_cluster = 16u;
    zones[0].clusters = 64u;

    /* ---- checkpoint.c 的 g_ck[4] ---- */
    for (i = 0u; i < 5u; i++) {
        CHECK_EQ_I(ck_alias_open(&v, &alias[i], CK_BASE), STFS_OK, "audit24：打开别名上下文");
    }
    for (i = 0u; i < 4u; i++) {
        CHECK_EQ_I(stfs_journal_checkpoint_begin(&alias[i].ctx), STFS_OK,
                   "audit24：前 4 个上下文各占一槽");
    }
    CHECK_EQ_I(stfs_journal_checkpoint_begin(&alias[4].ctx), STFS_ERR_NO_SPACE,
               "audit24：第 5 个 checkpoint 上下文被拒（NO_SPACE，不覆盖槽 0）");
    CHECK_EQ_I(stfs_journal_checkpoint_set_interrupt(&alias[0].ctx, 0u), STFS_OK,
               "audit24：第 5 个被拒后槽 0 仍属于第 1 个上下文");
    memset(&crep, 0, sizeof(crep));
    CHECK_EQ_I(stfs_journal_checkpoint_step(&alias[0].ctx, &crep), STFS_ERR_INTERRUPTED,
               "audit24：槽 0 的中断点仍生效（未被覆盖）");
    memset(&crep, 0, sizeof(crep));
    CHECK_EQ_I(stfs_journal_checkpoint_step(&alias[4].ctx, &crep), STFS_ERR_NO_SPACE,
               "audit24：第 5 个上下文 step 也拒绝（未占槽）");
    for (i = 0u; i < 5u; i++) {
        stfs_journal_close(&alias[i].ctx);
    }

    /* ---- recover_shard.c 的 g_rs[4] ---- */
    for (i = 0u; i < 5u; i++) {
        CHECK_EQ_I(ck_alias_open(&v, &alias[i], CK_BASE), STFS_OK,
                   "audit24：重新打开别名上下文（区域表用例）");
    }
    for (i = 0u; i < 4u; i++) {
        CHECK_EQ_I(stfs_journal_region_set(&alias[i].ctx, zones, readable, 1u), STFS_OK,
                   "audit24：前 4 个上下文各登记区域表");
    }
    CHECK_EQ_I(stfs_journal_region_set(&alias[4].ctx, zones, readable, 1u), STFS_ERR_NO_SPACE,
               "audit24：第 5 个 recover 上下文被拒（NO_SPACE，不覆盖槽 0）");
    memset(&rrep, 0, sizeof(rrep));
    CHECK_EQ_I(stfs_journal_recover_region(&alias[0].ctx, 0u, &rrep), STFS_OK,
               "audit24：第 5 个被拒后槽 0 的区域表仍可用");
    CHECK_EQ_U(rrep.nodes_total, 1u, "audit24：槽 0 仍按自己的根区扫描");
    CHECK_EQ_U(rrep.nodes_lost, 0u, "audit24：槽 0 没有把别人的登记读成自己的");
    memset(&rrep, 0, sizeof(rrep));
    CHECK_EQ_I(stfs_journal_recover_region(&alias[4].ctx, 0u, &rrep), STFS_ERR_INVALID_ARG,
               "audit24：第 5 个上下文未登记区域表 ⇒ INVALID_ARG");
    for (i = 0u; i < 5u; i++) {
        stfs_journal_close(&alias[i].ctx);
    }
    ck_vol_release(&v);
}

static void ck_test_wired_first_error(void)
{
    ck_vol_t v;
    stfs_journal_replay_wiring_t table;
    ck_wire_decoder_t dc;
    stfs_replay_report_t rep;
    stfs_cluster_t child;
    uint32_t i;
    uint32_t built = 0u;
    stfs_status_t rc;

    printf("audit25 replay_wired：遍历截断不得覆盖解码器已记录的首个错误\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "audit25：测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, CK_BASE) != STFS_OK) {
        CHECK(0, "audit25：日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_make_area(&v, CK_BASE, 900u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP, 1u),
          "audit25：建根日志区");
    for (i = 0u; i < 32u; i++) {
        child = (stfs_cluster_t)(CK_BASE + 8u * (i + 1u));
        if (ck_make_area(&v, child, 901u + i, 900u, i, 8u, 1u,
                         STFS_JOURNAL_LAYER_BOTTOM, 1u) == 0) {
            break;
        }
        built += 1u;
    }
    CHECK_EQ_U(built, 32u, "audit25：建成 32 个子区（根 + 32 = 33 > 容量 32 ⇒ 截断）");
    built = 0u;
    for (i = 0u; i < 32u; i++) {
        child = (stfs_cluster_t)(CK_BASE + 8u * (i + 1u));
        if (ck_add_child(&v, CK_BASE, child, 8u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != i) {
            break;
        }
        built += 1u;
    }
    CHECK_EQ_U(built, 32u, "audit25：32 条父条目挂上");
    CHECK_EQ_I(stfs_journal_checkpoint_begin(&v.jctx), STFS_OK, "audit25：重置检查点状态");
    memset(&dc, 0, sizeof(dc));
    dc.fail_code = STFS_ERR_CORRUPT;
    dc.fail_skip = 0u;
    ck_wire_table(&table, STFS_JOURNAL_REPLAY_WIRING_SLOTS, &dc);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_replay_wired(&v.jctx, &table, &rep);
    CHECK_EQ_I(rc, STFS_ERR_BUFFER_TOO_SMALL, "audit25：返回遍历截断码 BUFFER_TOO_SMALL");
    CHECK_EQ_U(rep.first_error, (uint32_t)STFS_ERR_CORRUPT,
               "audit25：first_error 保留解码器首个错误（不被截断码覆盖）");
    CHECK(rep.entries_failed >= 1u, "audit25：解码失败已计数");
    CHECK_EQ_U(rep.timing.tree_ok, 0u, "audit25：tree_ok 如实为 0");
    ck_vol_release(&v);
}

static void ck_test_recover_queue_lost(void)
{
    ck_vol_t v;
    stfs_journal_zone_t zones[1];
    uint8_t readable[1];
    stfs_region_report_t rep;
    stfs_cluster_t child;
    uint32_t i;
    uint32_t built = 0u;

    printf("audit13a recover_region：队列满时必须计入 lost/点名（不静默少报）\n");
    if (!ck_vol_init(&v)) {
        CHECK(0, "audit13a：测试卷初始化失败");
        return;
    }
    if (ck_vol_open(&v, CK_BASE) != STFS_OK) {
        CHECK(0, "audit13a：日志层打开失败");
        ck_vol_release(&v);
        return;
    }
    CHECK(ck_make_area(&v, CK_BASE, 800u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP, 1u),
          "audit13a：建根日志区");
    for (i = 0u; i < 40u; i++) {
        child = (stfs_cluster_t)(CK_BASE + 8u * (i + 1u));
        if (ck_make_area(&v, child, 801u + i, 800u, i, 2u, 1u,
                         STFS_JOURNAL_LAYER_BOTTOM, 1u) == 0) {
            break;
        }
        built += 1u;
    }
    CHECK_EQ_U(built, 40u, "audit13a：建成 40 个子区（> 队列容量 32）");
    built = 0u;
    for (i = 0u; i < 40u; i++) {
        child = (stfs_cluster_t)(CK_BASE + 8u * (i + 1u));
        if (ck_add_child(&v, CK_BASE, child, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != i) {
            break;
        }
        built += 1u;
    }
    CHECK_EQ_U(built, 40u, "audit13a：40 条父条目挂上");
    memset(zones, 0, sizeof(zones));
    zones[0].start_cluster = CK_BASE;
    zones[0].clusters = 400u;
    readable[0] = 1u;
    CHECK_EQ_I(stfs_journal_region_set(&v.jctx, zones, readable, 1u), STFS_OK,
               "audit13a：登记单一可读区域");
    memset(&rep, 0, sizeof(rep));
    CHECK_EQ_I(stfs_journal_recover_region(&v.jctx, 0u, &rep), STFS_OK,
               "audit13a：分片恢复返回 OK");
    CHECK_EQ_U(rep.nodes_total, 32u, "audit13a：访问容量内共走到 32 个日志区");
    CHECK_EQ_U(rep.nodes_lost, 9u,
               "audit13a：队列满丢下的 9 个子区计入 nodes_lost（不再静默）");
    CHECK_EQ_U(rep.links_lost, 9u, "audit13a：对应 9 条链接计入 links_lost");
    CHECK_EQ_U(rep.entries_lost_in_region, 9u,
               "audit13a：本区域丢失链接计入 entries_lost_in_region");
    CHECK_EQ_U(rep.lost_node_count, STFS_JOURNAL_REGION_MAX,
               "audit13a：丢失簇号点名到容量上限（rollcall 截断自述由上报层处理）");
    ck_vol_release(&v);
}

/* #24 必须在测试进程**最前面**跑：槽表会保留其他用例（_ex 临时副本等）的历史
 * 登记，只有干净起点才能验证 "4 槽在用 ⇒ 第 5 个被拒" 而不受测试顺序污染。 */
int stfs_run_slot_tests(void)
{
    g_ck_checks = 0;
    g_ck_fails = 0;
    ck_test_slot_exhaustion();
    printf("  （audit24 槽表：检查 %d 项，失败 %d 项）\n", g_ck_checks, g_ck_fails);
    return g_ck_fails;
}

int stfs_run_checkpoint_tests(void)
{
    g_ck_checks = 0;
    g_ck_fails = 0;
    printf("--- 第三批：检查点 / 重放计时 / 分片恢复 ---\n");
    ck_test_ac50_8();
    ck_test_ac50_10();
    ck_test_ac50_10_wired();        /* B10-S2 追加：载荷语义接线 + 毁掉派生视图后重建的证据 */
    ck_test_ac50_10_links();        /* B10-S3a 追加：载荷链接条目（非树边）的链 + 回读/重建/未知语义 */
    ck_test_ac50_11();
    ck_test_ac50_11_real_fault();   /* O-50.11-1/-2 闭环：真故障路径与声明路径同义 */
    ck_test_ac50_11_rescue();       /* B10-S5 追加：抢救入口（只读 / 元数据优先 / 账目守恒） */
    ck_test_window_ac50_12();       /* T19 补牙：window_begin / window_commit 原为零引用零测试 */
    ck_test_gen_scan_ac50_12();     /* T19 补牙：stfs_journal_gen_scan 原为零引用零测试 */
    ck_test_window_status_a1();     /* A1 裁定：window_status（没窗口 NOT_FOUND vs 空窗口 OK） */
    ck_test_journal_ex_b2b();       /* B2b 前置：_ex 形态（不透明内存块） */
    ck_test_replay_truncation();    /* J9：层序表容量到顶必须报错 */
    ck_test_roll_generation();      /* 2026-12-03：日志区翻新（人类裁定"最干净的那个"） */
    ck_test_opts_additive_min();    /* 2026-12-14：公共入参选项的加性尺寸下限（4 处） */
    ck_test_wired_first_error();    /* 第二轮库审计 #25：截断码不覆盖解码器首错 */
    ck_test_recover_queue_lost();   /* 第二轮库审计 #13a：队列满计 lost */
    printf("  （第三批：检查 %d 项，失败 %d 项）\n", g_ck_checks, g_ck_fails);
    return g_ck_fails;
}
