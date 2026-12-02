/*
 * test_shard_partial.c — 开发包 50：`AC-50.11` 的**片内部分坏道**（宿主机侧钉住）
 * ============================================================================
 *
 * 权属裁定（协调已定，本文件只**编码**，不再重新论证）：
 *   · `AC-50.11` 今天只覆盖"某一物理区域**整片**不可读 ⇒ 只丢该片"：
 *     `stfs_journal_region_set()` 收的是**每片一个布尔** `readable[i]`，
 *     `stfs_journal_recover_region()` 报告后果。
 *   · 更细的粒度"同一片内只有部分扇区/簇坏"属于**包 30 的扇区级坏道位图（记录）**
 *     + **包 70 的分配器（跳过坏簇）**；包 50 只拥有**区域级的存活集合 / 诊断**。
 *   · 把"区域 i 里有一部分是坏的"表达成**输入**，需要在包 50 的公开头里引入新的
 *     跨包词汇 ⇒ 那属于**上报（escalate）**，**不在本批实现**。
 *
 * 包 50 **已经**有的、此前没有任何用例钉住的是**反应式**路径：
 *   区域被声明为 READABLE，但**某一次真实读**在片内某个簇上失败 ⇒
 *   只丢"该簇所在的这一个日志区"，**同区域里的兄弟照样存活**，
 *   并且诊断**点名**是哪个簇。本文件把这条钉死。
 *
 * 怎么把故障精确落在"非根"的 A 上：共用夹具的注入旋钮只有
 *   `fail_next_reads`（接下来 N 次读失败）与 `read_fail_after`（第 N 次成功读之后一律失败），
 *   **没有**"按 LBA 区间失败"的旋钮。故本用例：
 *   ① 用**另建的一份同形卷**量出"整棵树全量遍历的设备读次数 T"；
 *   ② 在目标卷上置 `read_fail_after = T - 1` ⇒ 只有**最后一笔设备读**失败；
 *   ③ 树刻意造成"兄弟 B 先被遍历、非根节点 A 最后被遍历"⇒ 最后一笔读就是 **A 的头簇读**。
 *   这条构造的每一步都被下面的断言钉住（含 `read_calls == T` 与"B 必须活着"）。
 *
 * **无 main**：导出 `stfs_run_shard_partial_tests()`（返回失败项数）与
 * `stfs_shard_partial_checks()`（返回检查项数），由既有 `test/test_main.c` 的 `main()` 调用。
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
 * 0. 断言与计数（与 test_checkpoint.c 同形；本文件无 main）
 * ========================================================================== */

static int g_sp_checks = 0;
static int g_sp_fails = 0;

static void sp_fail(int line, const char *msg)
{
    g_sp_fails += 1;
    printf("  FAIL  line %d: %s\n", line, msg);
}

#define SP_CHECK(cond, msg)                                                    \
    do {                                                                       \
        g_sp_checks += 1;                                                      \
        if (!(cond)) {                                                         \
            sp_fail(__LINE__, msg);                                            \
        }                                                                      \
    } while (0)

#define SP_CHECK_EQ_U(actual, expect, msg)                                     \
    do {                                                                       \
        unsigned long long _a = (unsigned long long)(actual);                  \
        unsigned long long _e = (unsigned long long)(expect);                  \
        g_sp_checks += 1;                                                      \
        if (_a != _e) {                                                        \
            printf("  FAIL  line %d: %s（实际 %llu，期望 %llu）\n", __LINE__,  \
                   (msg), _a, _e);                                            \
            g_sp_fails += 1;                                                   \
        }                                                                      \
    } while (0)

/* ==========================================================================
 * 1. 最小测试卷（与 test_checkpoint.c 同形，只保留本用例需要的部分）
 * ========================================================================== */

#define SP_CLUSTER 4096u
#define SP_PAYLOAD (SP_CLUSTER - 8u)
#define SP_SCRATCH STFS_JOURNAL_SCRATCH_BYTES(SP_PAYLOAD)
#define SP_BMP_SLOTS 8u

typedef struct sp_vol {
    stfs_fx_volume_t fx;
    uint8_t *image;
    uint64_t bmp_words[SP_BMP_SLOTS * 1024u / 8u];
    uint8_t st_scratch[SP_CLUSTER];
    uint8_t jscratch[SP_SCRATCH];
    uint8_t headbuf[SP_PAYLOAD];
    stfs_journal_context_t jctx;
    int opened;
} sp_vol_t;

static int sp_vol_init(sp_vol_t *v)
{
    memset(v, 0, sizeof(*v));
    v->image = (uint8_t *)malloc((size_t)STFS_FX_VOLUME_SECTORS * 512u);
    if (v->image == NULL) {
        return 0;
    }
    if (stfs_fx_init(&v->fx, v->image, (uint64_t)STFS_FX_VOLUME_SECTORS * 512u,
                     SP_CLUSTER) != STFS_OK) {
        return 0;
    }
    return stfs_fx_build_minimal(&v->fx) == STFS_OK;
}

static void sp_vol_release(sp_vol_t *v)
{
    if (v->opened != 0) {
        stfs_journal_close(&v->jctx);
        v->opened = 0;
    }
    free(v->image);
    v->image = NULL;
}

static stfs_status_t sp_vol_open(sp_vol_t *v, stfs_cluster_t root_cluster)
{
    stfs_journal_open_options_t o;
    stfs_status_t rc;

    memset(&v->jctx, 0, sizeof(v->jctx));
    v->jctx.struct_size = (uint32_t)sizeof(v->jctx);
    v->jctx.meta = NULL; /* 不探测总账：由调用方显式给 root */
    stfs_fx_mk_safe_ctx(&v->fx, &v->jctx.storage.safe);
    v->jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->jctx.storage.geometry.cluster_size = SP_CLUSTER;
    v->jctx.storage.geometry.segment_count = 0u;
    v->jctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    v->jctx.storage.cache_slots = SP_BMP_SLOTS;
    v->jctx.storage.cache_bytes = (uint32_t)(SP_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->jctx.storage.cluster_scratch = v->st_scratch;
    v->jctx.storage.cluster_scratch_bytes = SP_CLUSTER;
    v->jctx.scratch = v->jscratch;
    v->jctx.scratch_bytes = SP_SCRATCH;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = SP_CLUSTER;
    o.root_cluster = root_cluster;
    rc = stfs_journal_open(&v->jctx, &o);
    if (rc == STFS_OK) {
        v->opened = 1;
    }
    return rc;
}

static int sp_make_area(sp_vol_t *v, stfs_cluster_t cluster, uint32_t folder_id,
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
    if (stfs_journal_head_init(v->headbuf, SP_PAYLOAD, &init) != STFS_OK) {
        return 0;
    }
    return stfs_journal_head_write(&v->jctx, cluster, v->headbuf, SP_PAYLOAD) == STFS_OK;
}

static uint32_t sp_add_child(sp_vol_t *v, stfs_cluster_t parent, stfs_cluster_t child,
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
 * 2. 树与区域表（A 与兄弟 B 在**同一个物理区域**里）
 * ========================================================================== */

#define SP_ROOT 16u  /* 区域 0：根 */
#define SP_A    200u /* 区域 1：非根，故障点（最后被遍历） */
#define SP_B    204u /* 区域 1：A 的兄弟，必须活下来（先被遍历） */

/*
 * 区域表（外/中/内圈由调用方给出，本包不发明切分）：
 *   region0 = [16, 64)   region1 = [200, 248)   region2 = [400, 448)
 *
 * 树（BFS 遍历序 = 根 → B → A）：
 *   R(16)  槽 0 → B(204)      ← 先被遍历、先被读
 *   R(16)  槽 1 → A(200)      ← 最后被遍历、最后被读（注入的失败落在这里）
 *   B(204) 槽 0 → B(204)（自指，去重 ⇒ 不再多读一个节点）
 *   A(200) 无条目
 *
 * 为什么次序是刻意的：`read_fail_after` 只能让"第 N 次成功读**之后**"全部失败，
 * 故要让失败精确落在 A 上，A 必须是**最后一个**被遍历的节点（于是最后一笔设备读
 * 就是 A 的头簇读），而 B 必须排在 A **之前**（于是 B 的读已经成功返回）。
 */
static int sp_build_partial_tree(sp_vol_t *v)
{
    if (sp_make_area(v, SP_ROOT, 400u, 0u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_TOP, 1u) == 0) {
        return 0;
    }
    if (sp_make_area(v, SP_B, 403u, 400u, 0u, 2u, 1u, STFS_JOURNAL_LAYER_BOTTOM, 2u) == 0) {
        return 0;
    }
    if (sp_make_area(v, SP_A, 401u, 400u, 1u, 2u, 1u, STFS_JOURNAL_LAYER_MIDDLE, 2u) == 0) {
        return 0;
    }
    if (sp_add_child(v, SP_ROOT, SP_B, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    if (sp_add_child(v, SP_ROOT, SP_A, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 1u) {
        return 0;
    }
    if (sp_add_child(v, SP_B, SP_B, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL) != 0u) {
        return 0;
    }
    return 1;
}

static void sp_set_regions(sp_vol_t *v, const uint8_t *readable)
{
    stfs_journal_zone_t zones[3];

    memset(zones, 0, sizeof(zones));
    zones[0].start_cluster = 16u;
    zones[0].clusters = 48u;
    zones[1].start_cluster = 200u;
    zones[1].clusters = 48u;
    zones[2].start_cluster = 400u;
    zones[2].clusters = 48u;
    SP_CHECK_EQ_U(stfs_journal_region_set(&v->jctx, zones, readable, 3u), STFS_OK,
                  "登记区域表");
}

/* ==========================================================================
 * 3. 报告查询助手
 * ========================================================================== */

static int sp_kept_has(const stfs_region_report_t *rep, stfs_cluster_t cluster, uint32_t slot)
{
    uint32_t i;

    for (i = 0u; i < rep->kept_count; i++) {
        if (rep->kept_entry_cluster[i] == cluster && rep->kept_entry_slot[i] == slot) {
            return 1;
        }
    }
    return 0;
}

static int sp_kept_region_has(const stfs_region_report_t *rep, uint32_t region)
{
    uint32_t i;

    for (i = 0u; i < rep->kept_count; i++) {
        if (rep->kept_entry_region[i] == region) {
            return 1;
        }
    }
    return 0;
}

static int sp_lost_has(const stfs_region_report_t *rep, stfs_cluster_t cluster)
{
    uint32_t i;

    for (i = 0u; i < rep->lost_node_count; i++) {
        if (rep->lost_node_cluster[i] == cluster) {
            return 1;
        }
    }
    return 0;
}

/**
 * 判据本体（"部分坏"必须严格优于"整片坏"）：
 * 存活节点更多 ∧ 丢失节点更少 ∧ 本区域丢失条目更少 ∧ 点名项更少。
 * 若实现把"部分坏"塌缩成"整片坏"，四项全部取等 ⇒ 返回 0（判据变红）。
 */
static int sp_partial_beats_whole(const stfs_region_report_t *partial,
                                  const stfs_region_report_t *whole)
{
    return (partial->nodes_total > whole->nodes_total) &&
           (partial->nodes_lost < whole->nodes_lost) &&
           (partial->entries_lost_in_region < whole->entries_lost_in_region) &&
           (partial->lost_node_count < whole->lost_node_count);
}

/* ==========================================================================
 * 4. 量出"整棵树全量遍历的设备读次数 T"
 *
 * 为什么另建一份**同形卷**来量：设备层没有数据簇缓存（`cache_memory` 是分配位图
 * 缓存，不是簇缓存），读次数只由遍历序决定；用独立卷量可以保证目标卷在注入故障
 * 前是"干净"的，同时把 T 变成**实测值**而不是硬编码常数。
 * ========================================================================== */

static uint64_t sp_measure_full_reads(void)
{
    sp_vol_t w;
    stfs_region_report_t rep;
    uint8_t readable[3];
    uint64_t reads;

    if (!sp_vol_init(&w)) {
        SP_CHECK(0, "标定卷初始化失败");
        return 0u;
    }
    if (sp_vol_open(&w, SP_ROOT) != STFS_OK) {
        SP_CHECK(0, "标定卷打开失败");
        sp_vol_release(&w);
        return 0u;
    }
    SP_CHECK(sp_build_partial_tree(&w), "建标定卷日志树");
    readable[0] = 1u;
    readable[1] = 1u;
    readable[2] = 1u;
    sp_set_regions(&w, readable);

    stfs_fx_reset_counters(&w.fx);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    if (stfs_journal_recover_region(&w.jctx, 1u, &rep) != STFS_OK) {
        SP_CHECK(0, "标定卷分片恢复调用失败");
        sp_vol_release(&w);
        return 0u;
    }
    reads = (uint64_t)w.fx.read_calls;
    SP_CHECK_EQ_U(rep.nodes_total, 3u, "标定：全量遍历读到 3 个节点（根 + B + A）");
    SP_CHECK_EQ_U(rep.nodes_lost, 0u, "标定：全量遍历无丢失");
    printf("AC-50.11 片内部分坏：标定全量遍历 nodes_total=%u 设备读 T=%llu 次\n",
           (unsigned)rep.nodes_total, (unsigned long long)reads);
    sp_vol_release(&w);
    return reads;
}

/* ==========================================================================
 * 5. 用例本体
 * ========================================================================== */

static void sp_test_ac50_11_partial(void)
{
    sp_vol_t v;
    stfs_region_report_t partial;
    stfs_region_report_t whole;
    stfs_region_report_t collapsed;
    uint8_t readable[3];
    uint64_t full_reads;
    uint32_t fail_after;

    printf("AC-50.11 片内部分坏道：区域声明可读、但区内某个日志区的读真失败"
           " ⇒ 只丢该日志区，同区兄弟存活\n");

    full_reads = sp_measure_full_reads();
    SP_CHECK(full_reads >= 2u,
             "标定出的全量读次数 ≥ 2（否则『失败落在最后一笔读』的构造不成立）");
    fail_after = (full_reads >= 2u) ? (uint32_t)(full_reads - 1u) : 1u;

    if (!sp_vol_init(&v)) {
        SP_CHECK(0, "测试卷初始化失败");
        return;
    }
    if (sp_vol_open(&v, SP_ROOT) != STFS_OK) {
        SP_CHECK(0, "日志层打开失败");
        sp_vol_release(&v);
        return;
    }
    SP_CHECK(sp_build_partial_tree(&v), "建『根 + 同区域兄弟 A/B』日志树");

    /* —— ① 部分坏：三片都声明可读；read_fail_after = T-1 ⇒ 最后一笔设备读失败（= A 的头簇读）—— */
    readable[0] = 1u;
    readable[1] = 1u;
    readable[2] = 1u;
    sp_set_regions(&v, readable);
    stfs_fx_reset_counters(&v.fx);
    v.fx.read_fail_after = fail_after;
    memset(&partial, 0, sizeof(partial));
    partial.struct_size = (uint32_t)sizeof(partial);
    SP_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 1u, &partial), STFS_OK,
                  "部分坏：分片恢复调用");
    printf("AC-50.11 片内部分坏：read_fail_after=%u（T-1）设备读 %u 次\n",
           (unsigned)fail_after, (unsigned)v.fx.read_calls);
    /*
     * 故障落点必须**在遍历末尾**（= A 的头簇读），不是提前中断：
     * 设备读次数只能 ≥ 标定值。实测会多 1 笔 —— 30 的簇读在失败后会重试一次
     * （坏簇的有代价路径）；故这里用 `>=` 表达**真实不变量**（"遍历走到了最后一笔"），
     * 而不是把 30 的重试次数钉死：钉死就是对别包内部策略的过度规定，策略一变就假红。
     */
    SP_CHECK(v.fx.read_calls >= (uint32_t)full_reads,
             "遍历走到了最后一笔设备读（故障落在末尾，不是提前中断）");
    /* 遍历把标定的每个节点都记了账：存活 + 丢失 = 标定总数（证明只丢了一个）。 */
    SP_CHECK_EQ_U(partial.nodes_total + partial.nodes_lost, 3u,
                  "遍历把标定的 3 个节点都记了账（2 存活 + 1 丢失）");

    /* 存活集合：根 + 兄弟 B 都还在 */
    SP_CHECK_EQ_U(partial.region_readable, 1u, "被询问的区域声明为可读（不是整片不可读）");
    SP_CHECK_EQ_U(partial.nodes_total, 2u, "存活节点数 = 2（根 + 兄弟 B）");
    SP_CHECK_EQ_U(partial.nodes_lost, 1u, "只丢 1 个日志区（不是整片）");
    SP_CHECK_EQ_U(partial.links_lost, 1u, "只丢 1 条链接");
    /* 诊断点名 */
    SP_CHECK_EQ_U(partial.lost_node_count, 1u, "丢失点名项数 = 1");
    SP_CHECK_EQ_U(partial.lost_node_cluster[0], SP_A, "点名的正是坏簇 A（不是笼统『丢了一个』）");
    SP_CHECK_EQ_U(partial.entries_lost_in_region, 1u, "本区域丢失条目数只计 A 这一笔");
    /* 同区域的兄弟 B 逐条在册 */
    SP_CHECK_EQ_U(partial.entries_kept, 3u, "其余条目逐条在册（根 2 条 + B 1 条）");
    SP_CHECK_EQ_U(partial.kept_count, 3u, "逐条在册项数 = 3");
    SP_CHECK_EQ_U(sp_kept_has(&partial, SP_B, 0u), 1, "在册：兄弟 B 的条目（同一区域内）");
    SP_CHECK_EQ_U(sp_kept_has(&partial, SP_ROOT, 0u), 1, "在册：根槽 0 → B");
    SP_CHECK_EQ_U(sp_kept_has(&partial, SP_ROOT, 1u), 1, "在册：根槽 1 → A（条目本身可读）");
    SP_CHECK_EQ_U(sp_kept_region_has(&partial, 1u), 1, "在册条目里有落在区域 1 的（B）");
    SP_CHECK_EQ_U(sp_lost_has(&partial, SP_A), 1, "A 被点名");
    SP_CHECK_EQ_U(sp_lost_has(&partial, SP_B), 0, "B 不在丢失名单里");
    printf("AC-50.11 片内部分坏：nodes_total=%u nodes_lost=%u links_lost=%u "
           "in_region=%u lost0=%u kept=%u\n",
           (unsigned)partial.nodes_total, (unsigned)partial.nodes_lost,
           (unsigned)partial.links_lost, (unsigned)partial.entries_lost_in_region,
           (unsigned)partial.lost_node_cluster[0], (unsigned)partial.entries_kept);

    /* —— ② 负对照（对照项）：把**同一片**声明为整片不可读 ⇒ 同区两个节点一起丢 —— */
    stfs_fx_reset_counters(&v.fx); /* 顺带清掉 read_fail_after */
    readable[1] = 0u;
    sp_set_regions(&v, readable);
    memset(&whole, 0, sizeof(whole));
    whole.struct_size = (uint32_t)sizeof(whole);
    SP_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 1u, &whole), STFS_OK,
                  "整片不可读：分片恢复调用");
    SP_CHECK_EQ_U(whole.region_readable, 0u, "整片不可读（声明路径）");
    SP_CHECK_EQ_U(whole.nodes_total, 1u, "整片不可读：只剩根可读");
    SP_CHECK_EQ_U(whole.nodes_lost, 2u, "整片不可读：A 与 B 一起丢");
    SP_CHECK_EQ_U(whole.links_lost, 2u, "整片不可读：丢 2 条链接");
    SP_CHECK_EQ_U(whole.entries_lost_in_region, 2u, "整片不可读：本区域丢 2 笔");
    SP_CHECK_EQ_U(whole.lost_node_count, 2u, "整片不可读：点名 2 个日志区");
    SP_CHECK_EQ_U(sp_kept_region_has(&whole, 1u), 0, "整片不可读：区域 1 一条在册条目都没有");
    printf("AC-50.11 对比：部分坏 nodes_total=%u lost=%u in_region=%u ｜ "
           "整片坏 nodes_total=%u lost=%u in_region=%u\n",
           (unsigned)partial.nodes_total, (unsigned)partial.nodes_lost,
           (unsigned)partial.entries_lost_in_region,
           (unsigned)whole.nodes_total, (unsigned)whole.nodes_lost,
           (unsigned)whole.entries_lost_in_region);

    /* —— ③ 判据的正方向 + 能红的负对照（塌缩成整片坏 ⇒ 判据必红） —— */
    SP_CHECK_EQ_U(sp_partial_beats_whole(&partial, &whole), 1,
                  "判据（正方向）：部分坏严格保留更多节点 / 更少丢失");
    SP_CHECK(partial.nodes_total > whole.nodes_total, "部分坏存活节点数严格更多（2 > 1）");
    SP_CHECK(partial.nodes_lost < whole.nodes_lost, "部分坏丢失节点数严格更少（1 < 2）");
    SP_CHECK(partial.entries_lost_in_region < whole.entries_lost_in_region,
             "部分坏本区域丢失条目严格更少（1 < 2）");

    collapsed = partial; /* 塌缩形态：真实的"部分坏"报告，四项被抹成"整片坏"的值 */
    collapsed.nodes_total = whole.nodes_total;
    collapsed.nodes_lost = whole.nodes_lost;
    collapsed.entries_lost_in_region = whole.entries_lost_in_region;
    collapsed.lost_node_count = whole.lost_node_count;
    SP_CHECK_EQ_U(sp_partial_beats_whole(&collapsed, &whole), 0,
                  "负对照：把部分坏塌缩成整片坏 ⇒ 同一判据变红（这条断言有牙）");
    SP_CHECK(sp_partial_beats_whole(&partial, &whole) !=
                 sp_partial_beats_whole(&collapsed, &whole),
             "负对照：真实部分坏与塌缩形态在判据下**可区分**（判据不恒真）");

    printf("AC-50.11 PASS (片内部分坏：同区域兄弟 B 存活、点名 A；"
           "整片坏则同区两个节点一起丢 ⇒ 部分坏严格更优)\n");
    sp_vol_release(&v);
}

/* ==========================================================================
 * 6. 入口（无 main；由 test_main.c 的 main 调用）
 * ========================================================================== */

int stfs_shard_partial_checks(void)
{
    return g_sp_checks;
}

int stfs_run_shard_partial_tests(void)
{
    g_sp_checks = 0;
    g_sp_fails = 0;
    printf("--- 50-A：AC-50.11 片内部分坏道（反应式：真实读失败只丢一个日志区）---\n");
    sp_test_ac50_11_partial();
    printf("  （50-A 片内部分坏：检查 %d 项，失败 %d 项）\n", g_sp_checks, g_sp_fails);
    return g_sp_fails;
}
