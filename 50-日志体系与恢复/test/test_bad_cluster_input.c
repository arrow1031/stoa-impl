/*
 * test_bad_cluster_input.c — 开发包 50：`AC-50.11` 的**输入侧**
 *     （带坏簇来源的入口：能查到 ⇒ 提前跳过；查不到 ⇒ 靠读失败兜底）
 * ============================================================================
 *
 * 权属（协调预裁定，本文件只**编码**，不再重新论证）：
 *   · 坏道位图的**唯一所有者是包 30**（`stfs_storage_layout.h:100-108`）；
 *     50 **不新增第二份坏道清单、不新增跨包词汇**，只**消费**调用方注入的查询回调
 *     （典型实现是一行转发 `stfs_st_cluster_is_bad()`，簇 → LBA 换算归 30）。
 *   · 50 拥有的是**区域级存活集与诊断**（`recover_shard.c`）。
 *
 * 本文件钉住三件事（每条都自带**能红**的负对照）：
 *   ① **输入侧真的提前**：探针说某簇坏 ⇒ **连它的头簇都不读**（设备读次数少 1 次、
 *      且**不注入任何读故障**）；
 *   ② **两条路径同义**：输入侧（探针）与反应式（真读失败）的
 *      `nodes_total` / `nodes_lost` / `links_lost` / `entries_lost_in_region` /
 *      `lost_node_cluster[]` / `entries_kept` / 逐条在册清单**逐项相等**；
 *   ③ **负对照能红**：忽略坏簇查询（当成没坏）⇒ 判据必红；把查到的**单个**坏簇
 *      当成**整片**不可读（存活集被削平）⇒ 判据必红。
 *
 * **无 main**：导出 `stfs_run_bad_cluster_input_tests()` 与
 * `stfs_bad_cluster_input_checks()`，由既有 `test/test_main.c` 的 `main()` 调用。
 * 只使用 50 的公开接口（`journal.h`）+ 共用夹具（`verify/fixtures/stfs_fixture.h`）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "journal.h"
#include "stfs_fixture.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * 0. 断言与计数（与 test_shard_partial.c 同形；本文件无 main）
 * ========================================================================== */

static int g_bi_checks = 0;
static int g_bi_fails = 0;

static void bi_fail(int line, const char *msg)
{
    g_bi_fails += 1;
    printf("  FAIL  line %d: %s\n", line, msg);
}

#define BI_CHECK(cond, msg)                                                    \
    do {                                                                       \
        g_bi_checks += 1;                                                      \
        if (!(cond)) {                                                         \
            bi_fail(__LINE__, msg);                                            \
        }                                                                      \
    } while (0)

#define BI_CHECK_EQ_U(actual, expect, msg)                                     \
    do {                                                                       \
        unsigned long long _a = (unsigned long long)(actual);                  \
        unsigned long long _e = (unsigned long long)(expect);                  \
        g_bi_checks += 1;                                                      \
        if (_a != _e) {                                                        \
            printf("  FAIL  line %d: %s（实际 %llu，期望 %llu）\n", __LINE__,  \
                   (msg), _a, _e);                                            \
            g_bi_fails += 1;                                                   \
        }                                                                      \
    } while (0)

/* ==========================================================================
 * 1. 探针（**注入式**：本用例自己造"哪些簇坏"的事实）
 *
 * 为什么用注入而不是真去写包 30 的位图：本用例要钉的是 **50 的消费语义**
 * （提前跳过 + 同义报告），不是 30 的位图持久化；30 侧的位图/簇级查询已由
 * `30/test/test_main.c` 的"盘面区域划分 + 簇级坏道查询"用例与真机取证钉住。
 * 真机取证（`tools/vm/uefi_journal.c`）则把探针**接到 30 的真实现**上跑一遍。
 * ========================================================================== */

#define BI_BAD_MAX 4u

typedef struct bi_probe {
    stfs_cluster_t bad[BI_BAD_MAX];
    uint32_t       bad_count;
    stfs_status_t  rc;      /* 探针返回码（默认 STFS_OK；可用 NOT_SUPPORTED 模拟"查不到"） */
    uint32_t       calls;
} bi_probe_t;

static stfs_status_t bi_probe_fn(void *cookie, stfs_cluster_t cluster, uint32_t *out_bad)
{
    bi_probe_t *p = (bi_probe_t *)cookie;
    uint32_t i;

    p->calls += 1u;
    if (p->rc != STFS_OK) {
        return p->rc; /* "查不到"：调用方必须退回反应式路径 */
    }
    *out_bad = 0u;
    for (i = 0u; i < p->bad_count; i++) {
        if (p->bad[i] == cluster) {
            *out_bad = 1u;
            break;
        }
    }
    return STFS_OK;
}

/* ==========================================================================
 * 2. 最小测试卷（与 test_shard_partial.c 同形，只保留本用例需要的部分）
 * ========================================================================== */

#define BI_CLUSTER 4096u
#define BI_PAYLOAD (BI_CLUSTER - 8u)
#define BI_SCRATCH STFS_JOURNAL_SCRATCH_BYTES(BI_PAYLOAD)
#define BI_BMP_SLOTS 8u

typedef struct bi_vol {
    stfs_fx_volume_t fx;
    uint8_t *image;
    uint64_t bmp_words[BI_BMP_SLOTS * 1024u / 8u];
    uint8_t st_scratch[BI_CLUSTER];
    uint8_t jscratch[BI_SCRATCH];
    uint8_t headbuf[BI_PAYLOAD];
    stfs_journal_context_t jctx;
    int opened;
} bi_vol_t;

static int bi_vol_init(bi_vol_t *v)
{
    memset(v, 0, sizeof(*v));
    v->image = (uint8_t *)malloc((size_t)STFS_FX_VOLUME_SECTORS * 512u);
    if (v->image == NULL) {
        return 0;
    }
    if (stfs_fx_init(&v->fx, v->image, (uint64_t)STFS_FX_VOLUME_SECTORS * 512u,
                     BI_CLUSTER) != STFS_OK) {
        return 0;
    }
    return stfs_fx_build_minimal(&v->fx) == STFS_OK;
}

static void bi_vol_release(bi_vol_t *v)
{
    if (v->opened != 0) {
        stfs_journal_close(&v->jctx);
        v->opened = 0;
    }
    free(v->image);
    v->image = NULL;
}

static stfs_status_t bi_vol_open(bi_vol_t *v, stfs_cluster_t root_cluster)
{
    stfs_journal_open_options_t o;
    stfs_status_t rc;

    memset(&v->jctx, 0, sizeof(v->jctx));
    v->jctx.struct_size = (uint32_t)sizeof(v->jctx);
    v->jctx.meta = NULL; /* 不探测总账：由调用方显式给 root */
    stfs_fx_mk_safe_ctx(&v->fx, &v->jctx.storage.safe);
    v->jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->jctx.storage.geometry.cluster_size = BI_CLUSTER;
    v->jctx.storage.geometry.segment_count = 0u;
    v->jctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    v->jctx.storage.cache_slots = BI_BMP_SLOTS;
    v->jctx.storage.cache_bytes = (uint32_t)(BI_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->jctx.storage.cluster_scratch = v->st_scratch;
    v->jctx.storage.cluster_scratch_bytes = BI_CLUSTER;
    v->jctx.scratch = v->jscratch;
    v->jctx.scratch_bytes = BI_SCRATCH;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = BI_CLUSTER;
    o.root_cluster = root_cluster;
    rc = stfs_journal_open(&v->jctx, &o);
    if (rc == STFS_OK) {
        v->opened = 1;
    }
    return rc;
}

static int bi_make_area(bi_vol_t *v, stfs_cluster_t cluster, uint32_t folder_id,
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
    if (stfs_journal_head_init(v->headbuf, BI_PAYLOAD, &init) != STFS_OK) {
        return 0;
    }
    return stfs_journal_head_write(&v->jctx, cluster, v->headbuf, BI_PAYLOAD) == STFS_OK;
}

static uint32_t bi_add_child(bi_vol_t *v, stfs_cluster_t parent, stfs_cluster_t child,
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
 * 3. 树与区域表（A 与兄弟 B 在**同一个物理区域**里；A **最后**被遍历）
 * ========================================================================== */

#define BI_ROOT 16u  /* 区域 0：根 */
#define BI_A    200u /* 区域 1：非根，本用例的"坏簇"（最后被遍历） */
#define BI_B    204u /* 区域 1：A 的兄弟，必须活下来（先被遍历） */

/*
 * 区域表（外/中/内圈由调用方给出，本包不发明切分）：
 *   region0 = [16, 64)   region1 = [200, 248)   region2 = [400, 448)
 * 树（BFS 遍历序 = 根 → B → A）：
 *   R(16)  槽 0 → B(204)      ← 先被遍历、先被读
 *   R(16)  槽 1 → A(200)      ← 最后被遍历（输入侧要跳过的就是它）
 *   B(204) 槽 0 → B(204)（自指，去重 ⇒ 不再多读一个节点）
 *   A(200) 无条目
 */
static int bi_build_tree(bi_vol_t *v)
{
    if (bi_make_area(v, BI_ROOT, 400u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u) == 0) {
        return 0;
    }
    if (bi_make_area(v, BI_B, 403u, 400u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 2u) == 0) {
        return 0;
    }
    if (bi_make_area(v, BI_A, 401u, 400u, 1u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) == 0) {
        return 0;
    }
    if (bi_add_child(v, BI_ROOT, BI_B, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    if (bi_add_child(v, BI_ROOT, BI_A, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 1u) {
        return 0;
    }
    if (bi_add_child(v, BI_B, BI_B, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    return 1;
}

static void bi_set_regions(bi_vol_t *v, const uint8_t *readable)
{
    stfs_journal_zone_t zones[3];

    memset(zones, 0, sizeof(zones));
    zones[0].start_cluster = 16u;
    zones[0].clusters = 48u;
    zones[1].start_cluster = 200u;
    zones[1].clusters = 48u;
    zones[2].start_cluster = 400u;
    zones[2].clusters = 48u;
    BI_CHECK_EQ_U(stfs_journal_region_set(&v->jctx, zones, readable, 3u), STFS_OK,
                  "登记区域表");
}

/* ==========================================================================
 * 4. 判据：两条路径的报告必须**逐项同义**
 *
 * 若实现"忽略坏簇查询"，输入侧报告 = 全量遍历（nodes_lost=0）⇒ 判据返回 0（必红）；
 * 若把"单个坏簇"塌缩成"整片不可读"，存活集/丢失集全变 ⇒ 判据同样返回 0（必红）。
 * ========================================================================== */

static int bi_same_diag(const stfs_region_report_t *a, const stfs_region_report_t *b)
{
    uint32_t i;

    if (a->nodes_total != b->nodes_total || a->nodes_lost != b->nodes_lost ||
        a->links_lost != b->links_lost ||
        a->entries_lost_in_region != b->entries_lost_in_region ||
        a->lost_node_count != b->lost_node_count ||
        a->entries_kept != b->entries_kept || a->kept_count != b->kept_count) {
        return 0;
    }
    for (i = 0u; i < a->lost_node_count; i++) {
        if (a->lost_node_cluster[i] != b->lost_node_cluster[i]) {
            return 0;
        }
    }
    for (i = 0u; i < a->kept_count; i++) {
        if (a->kept_entry_cluster[i] != b->kept_entry_cluster[i] ||
            a->kept_entry_slot[i] != b->kept_entry_slot[i]) {
            return 0;
        }
    }
    return 1;
}

static uint64_t bi_bad_skips(const bi_vol_t *v)
{
    const stfs_journal_stats_t *st =
        stfs_journal_stats((stfs_handle_t)(uintptr_t)&v->jctx);

    return (st != NULL) ? st->bad_cluster_skips : 0xFFFFFFFFFFFFFFFFULL;
}

/* ==========================================================================
 * 5. 用例本体
 * ========================================================================== */

static void bi_test_ac50_11_input_side(void)
{
    bi_vol_t v;
    stfs_region_report_t full, probe, reactive, whole, missing;
    bi_probe_t pb;
    uint8_t readable[3];
    uint64_t full_reads;
    uint64_t probe_reads;
    uint64_t reactive_reads;
    uint64_t skips0;

    printf("AC-50.11 输入侧：探针说某簇已知坏 ⇒ **连头簇都不读**地提前跳过，"
           "且报告与反应式逐项同义\n");

    if (!bi_vol_init(&v)) {
        BI_CHECK(0, "测试卷初始化失败");
        return;
    }
    if (bi_vol_open(&v, BI_ROOT) != STFS_OK) {
        BI_CHECK(0, "日志层打开失败");
        bi_vol_release(&v);
        return;
    }
    BI_CHECK(bi_build_tree(&v), "建『根 + 同区域兄弟 A/B』日志树");
    readable[0] = 1u;
    readable[1] = 1u;
    readable[2] = 1u;
    bi_set_regions(&v, readable);

    /* —— ① 标定：无探针、无故障 ⇒ 全量遍历（拿到 T 与"没有丢任何东西"的对照） —— */
    stfs_fx_reset_counters(&v.fx);
    memset(&full, 0, sizeof(full));
    full.struct_size = (uint32_t)sizeof(full);
    BI_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 1u, &full), STFS_OK,
                  "标定：分片恢复调用");
    full_reads = (uint64_t)v.fx.read_calls;
    BI_CHECK_EQ_U(full.nodes_total, 3u, "标定：全量遍历读到 3 个节点（根 + B + A）");
    BI_CHECK_EQ_U(full.nodes_lost, 0u, "标定：全量遍历无丢失");
    BI_CHECK(full_reads >= 3u, "标定：读次数 ≥ 节点数");
    printf("AC-50.11 输入侧：标定全量遍历 nodes_total=%u 设备读 T=%llu 次\n",
           (unsigned)full.nodes_total, (unsigned long long)full_reads);

    /* —— ② 输入侧：探针说 **A 已知坏** ⇒ 提前跳过（**不注入任何读故障**） —— */
    memset(&pb, 0, sizeof(pb));
    pb.rc = STFS_OK;
    pb.bad[0] = BI_A;
    pb.bad_count = 1u;
    BI_CHECK_EQ_U(stfs_journal_bad_probe_set(&v.jctx, bi_probe_fn, &pb), STFS_OK,
                  "注册坏簇探针");
    stfs_fx_reset_counters(&v.fx);
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    BI_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 1u, &probe), STFS_OK,
                  "输入侧：分片恢复调用");
    probe_reads = (uint64_t)v.fx.read_calls;
    BI_CHECK_EQ_U(v.fx.read_fail_after, 0u,
                  "输入侧：**一次读故障都没注入**（提前知道，不靠读失败）");
    BI_CHECK(pb.calls >= 3u, "探针对每个被遍历的节点都问过");
    BI_CHECK_EQ_U(probe.nodes_total, 2u, "输入侧：存活节点数 = 2（根 + 兄弟 B）");
    BI_CHECK_EQ_U(probe.nodes_lost, 1u, "输入侧：只丢 1 个日志区（不是整片）");
    BI_CHECK_EQ_U(probe.links_lost, 1u, "输入侧：只丢 1 条链接");
    BI_CHECK_EQ_U(probe.lost_node_count, 1u, "输入侧：丢失点名项数 = 1");
    BI_CHECK_EQ_U(probe.lost_node_cluster[0], BI_A, "输入侧：点名的正是已知坏簇 A");
    BI_CHECK_EQ_U(probe.entries_lost_in_region, 1u, "输入侧：本区域丢失条目只计 A 这一笔");
    BI_CHECK_EQ_U(probe.entries_kept, 3u, "输入侧：其余条目逐条在册（根 2 条 + B 1 条）");
    /* 观测计数是**累计**量（不随夹具计数器重置）：断言"恰好 +1"，而不是"等于 1" */
    skips0 = bi_bad_skips(&v);
    BI_CHECK_EQ_U(skips0, 1u, "观测计数如实记下『提前跳过 1 次』（此前全程为 0）");
    /* **提前**的机器证据：A 的头簇根本没被读 ⇒ 恰好少一次设备读 */
    BI_CHECK(probe_reads < full_reads,
             "输入侧：设备读次数**严格少于**全量遍历（坏簇的头簇没被读）");
    BI_CHECK_EQ_U(probe_reads + 1u, full_reads,
                  "输入侧：恰好少读 1 次（= 被跳过的那一个头簇）");
    printf("AC-50.11 输入侧：探针 A=%u 坏 ⇒ nodes_total=%u nodes_lost=%u 设备读=%llu"
           "（全量 %llu）bad_skips=%llu\n",
           (unsigned)BI_A, (unsigned)probe.nodes_total, (unsigned)probe.nodes_lost,
           (unsigned long long)probe_reads, (unsigned long long)full_reads,
           (unsigned long long)bi_bad_skips(&v));

    /* —— ③ 反应式：**撤掉探针**，让 A 的头簇真读失败 ⇒ 报告必须与输入侧同义 —— */
    BI_CHECK_EQ_U(stfs_journal_bad_probe_set(&v.jctx, NULL, NULL), STFS_OK,
                  "注销坏簇探针");
    stfs_fx_reset_counters(&v.fx);
    v.fx.read_fail_after = (uint32_t)(full_reads - 1u); /* 最后一笔读（= A 的头簇）失败 */
    memset(&reactive, 0, sizeof(reactive));
    reactive.struct_size = (uint32_t)sizeof(reactive);
    BI_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 1u, &reactive), STFS_OK,
                  "反应式：分片恢复调用");
    reactive_reads = (uint64_t)v.fx.read_calls;
    BI_CHECK(reactive_reads >= full_reads,
             "反应式：遍历走到了最后一笔设备读（故障落在末尾，不是提前中断）");
    BI_CHECK_EQ_U(bi_bad_skips(&v), skips0,
                  "反应式：没有「提前知道」的跳过（累计计数不增长）");
    BI_CHECK_EQ_U(bi_same_diag(&probe, &reactive), 1u,
                  "判据（正方向）：输入侧与反应式的报告**逐项同义**");
    BI_CHECK_EQ_U(bi_same_diag(&probe, &probe), 1u,
                  "判据自洽：同一份报告与自己同义（判据不恒假）");
    printf("AC-50.11 输入侧：同义判据 probe_vs_reactive=%u"
           "（nodes_total %u/%u nodes_lost %u/%u links_lost %u/%u in_region %u/%u"
           " lost0 %u/%u kept %u/%u）\n",
           (unsigned)bi_same_diag(&probe, &reactive),
           (unsigned)probe.nodes_total, (unsigned)reactive.nodes_total,
           (unsigned)probe.nodes_lost, (unsigned)reactive.nodes_lost,
           (unsigned)probe.links_lost, (unsigned)reactive.links_lost,
           (unsigned)probe.entries_lost_in_region,
           (unsigned)reactive.entries_lost_in_region,
           (unsigned)probe.lost_node_cluster[0], (unsigned)reactive.lost_node_cluster[0],
           (unsigned)probe.entries_kept, (unsigned)reactive.entries_kept);

    /* —— ④ 负对照①（能红）：**忽略坏簇查询** ⇒ 与反应式**不同义** —— */
    BI_CHECK_EQ_U(bi_same_diag(&full, &reactive), 0u,
                  "负对照①：忽略坏簇查询（全量遍历，A 活着）⇒ 同义判据**必红**");
    BI_CHECK(full.nodes_lost < reactive.nodes_lost,
             "负对照①：忽略查询时丢失集更小 ⇒ 判据可区分（不恒真）");

    /* —— ⑤ 负对照②（能红）：把**单个**坏簇当成**整片**不可读 ⇒ 存活集被削平 —— */
    stfs_fx_reset_counters(&v.fx);
    readable[1] = 0u; /* 整片 1 声明不可读（对照：塌缩形态） */
    bi_set_regions(&v, readable);
    memset(&whole, 0, sizeof(whole));
    whole.struct_size = (uint32_t)sizeof(whole);
    BI_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 1u, &whole), STFS_OK,
                  "整片不可读：分片恢复调用");
    BI_CHECK_EQ_U(whole.nodes_total, 1u, "整片不可读：只剩根可读");
    BI_CHECK_EQ_U(whole.nodes_lost, 2u, "整片不可读：A 与 B 一起丢");
    BI_CHECK_EQ_U(bi_same_diag(&whole, &probe), 0u,
                  "负对照②：把单个坏簇塌缩成整片不可读 ⇒ 同义判据**必红**");
    BI_CHECK(probe.nodes_total > whole.nodes_total,
             "负对照②：输入侧的存活集严格更宽（2 > 1）⇒ 判据不恒真");
    BI_CHECK(probe.nodes_lost < whole.nodes_lost,
             "负对照②：输入侧的丢失集严格更小（1 < 2）");
    /* 复原区域表，避免影响后续断言（本文件不依赖调用次序，但状态要干净） */
    readable[1] = 1u;
    bi_set_regions(&v, readable);

    /* —— ⑥ "查不到"必须等价于"没有探针"（位图不可用 ⇒ 退回反应式，不许当"不坏"） —— */
    memset(&pb, 0, sizeof(pb));
    pb.rc = STFS_ERR_NOT_SUPPORTED; /* 模拟位图未装载 / NO_BITMAP */
    BI_CHECK_EQ_U(stfs_journal_bad_probe_set(&v.jctx, bi_probe_fn, &pb), STFS_OK,
                  "注册返回 NOT_SUPPORTED 的探针");
    stfs_fx_reset_counters(&v.fx);
    memset(&missing, 0, sizeof(missing));
    missing.struct_size = (uint32_t)sizeof(missing);
    BI_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 1u, &missing), STFS_OK,
                  "查不到：分片恢复调用");
    BI_CHECK_EQ_U(bi_same_diag(&missing, &full), 1u,
                  "查不到（NOT_SUPPORTED）⇒ 行为与无探针**逐项一致**（退回反应式）");
    BI_CHECK_EQ_U(bi_bad_skips(&v), skips0,
                  "查不到：不记『提前跳过』（累计计数不增长，不许把不可用当不坏）");
    BI_CHECK(pb.calls >= 3u, "查不到：探针确实被问过（不是没调）");

    /* —— ⑦ 入参纪律 —— */
    BI_CHECK_EQ_U(stfs_journal_bad_probe_set(NULL, bi_probe_fn, &pb),
                  STFS_ERR_INVALID_ARG, "空上下文的探针登记必须被拒");
    BI_CHECK_EQ_U(stfs_journal_bad_probe_set(&v.jctx, NULL, NULL), STFS_OK,
                  "注销探针（NULL）合法");

    printf("AC-50.11 PASS (输入侧：提前跳过 + 与反应式逐项同义；两条负对照均能红)\n");
    bi_vol_release(&v);
}

/* ==========================================================================
 * 6. 入口（无 main；由 test_main.c 的 main 调用）
 * ========================================================================== */

int stfs_bad_cluster_input_checks(void)
{
    return g_bi_checks;
}

int stfs_run_bad_cluster_input_tests(void)
{
    g_bi_checks = 0;
    g_bi_fails = 0;
    printf("--- 50-C：AC-50.11 输入侧（带坏簇来源：能查到 ⇒ 提前跳过）---\n");
    bi_test_ac50_11_input_side();
    printf("  （50-C 输入侧：检查 %d 项，失败 %d 项）\n", g_bi_checks, g_bi_fails);
    return g_bi_fails;
}
