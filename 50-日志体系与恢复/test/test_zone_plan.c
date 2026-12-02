/*
 * test_zone_plan.c — 开发包 50：`W2` 的**消费侧**
 *     （盘面物理区域划分归包 30；50 只消费，并保留"显式传入区域表"的既有能力）
 * ============================================================================
 *
 * 权属裁定（`COORDINATION.md` §5.9 判据 3：「块做不了的活换块」）：
 *   设计稿 `:251-252` / `:443-445` 要求"物理距离尽量远（外/中/内圈分布）"且"恢复时按物理
 *   区域分片扫描"，却**没有指派实现者**；而 50 的 `journal.h:685-686` 明写"本包**不发明
 *   第二份区域划分**"。⇒ 划分归**持有几何、簇 ↔ LBA 换算与设备自述权责**的 **30**
 *   （`stfs_st_zone_plan()`，见 `stfs_storage_layout.h` §5）。
 *
 * 本文件钉住四件事（每条都自带**能红**的负对照）：
 *   ① **消费**：`stfs_journal_region_set_from_geometry()` 拿 30 的划分登记成功，
 *      且与**测试侧独立复算**的簇空间一致；
 *   ② **区域边界不得被当成可写区域**：每片首簇映射出的 LBA 都落在数据区内
 *      （测试侧独立复算；压住元数据 / 越界 ⇒ 判据返回 0）；
 *   ③ **区域表与几何不一致时必须在入口报错**：几何压住元数据 ⇒ 30 拒绝、50 **原样上抛**
 *      且**什么都不登记**（不夹取、不返回"差不多"的划分）；
 *   ④ **既有能力保留**：`stfs_journal_region_set()`（调用方显式传入区域表）仍可用
 *      ——既有用例与真机取证都依赖它。
 *
 * **无 main**：导出 `stfs_run_zone_plan_tests()` 与 `stfs_zone_plan_checks()`，
 * 由既有 `test/test_main.c` 的 `main()` 调用。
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

static int g_zp_checks = 0;
static int g_zp_fails = 0;

static void zp_fail(int line, const char *msg)
{
    g_zp_fails += 1;
    printf("  FAIL  line %d: %s\n", line, msg);
}

#define ZP_CHECK(cond, msg)                                                    \
    do {                                                                       \
        g_zp_checks += 1;                                                      \
        if (!(cond)) {                                                         \
            zp_fail(__LINE__, msg);                                            \
        }                                                                      \
    } while (0)

#define ZP_CHECK_EQ_U(actual, expect, msg)                                     \
    do {                                                                       \
        unsigned long long _a = (unsigned long long)(actual);                  \
        unsigned long long _e = (unsigned long long)(expect);                  \
        g_zp_checks += 1;                                                      \
        if (_a != _e) {                                                        \
            printf("  FAIL  line %d: %s（实际 %llu，期望 %llu）\n", __LINE__,  \
                   (msg), _a, _e);                                            \
            g_zp_fails += 1;                                                   \
        }                                                                      \
    } while (0)

/* ==========================================================================
 * 1. 最小测试卷（与 test_shard_partial.c 同形，只保留本用例需要的部分）
 * ========================================================================== */

#define ZP_CLUSTER 4096u
#define ZP_PAYLOAD (ZP_CLUSTER - 8u)
#define ZP_SCRATCH STFS_JOURNAL_SCRATCH_BYTES(ZP_PAYLOAD)
#define ZP_BMP_SLOTS 8u

typedef struct zp_vol {
    stfs_fx_volume_t fx;
    uint8_t *image;
    uint64_t bmp_words[ZP_BMP_SLOTS * 1024u / 8u];
    uint8_t st_scratch[ZP_CLUSTER];
    uint8_t jscratch[ZP_SCRATCH];
    stfs_journal_context_t jctx;
    int opened;
} zp_vol_t;

static int zp_vol_init(zp_vol_t *v)
{
    memset(v, 0, sizeof(*v));
    v->image = (uint8_t *)malloc((size_t)STFS_FX_VOLUME_SECTORS * 512u);
    if (v->image == NULL) {
        return 0;
    }
    if (stfs_fx_init(&v->fx, v->image, (uint64_t)STFS_FX_VOLUME_SECTORS * 512u,
                     ZP_CLUSTER) != STFS_OK) {
        return 0;
    }
    return stfs_fx_build_minimal(&v->fx) == STFS_OK;
}

static void zp_vol_release(zp_vol_t *v)
{
    if (v->opened != 0) {
        stfs_journal_close(&v->jctx);
        v->opened = 0;
    }
    free(v->image);
    v->image = NULL;
}

static stfs_status_t zp_vol_open(zp_vol_t *v, stfs_cluster_t root_cluster)
{
    stfs_journal_open_options_t o;
    stfs_status_t rc;

    memset(&v->jctx, 0, sizeof(v->jctx));
    v->jctx.struct_size = (uint32_t)sizeof(v->jctx);
    v->jctx.meta = NULL;
    stfs_fx_mk_safe_ctx(&v->fx, &v->jctx.storage.safe);
    v->jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->jctx.storage.geometry.cluster_size = ZP_CLUSTER;
    v->jctx.storage.geometry.segment_count = 0u;
    v->jctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    v->jctx.storage.cache_slots = ZP_BMP_SLOTS;
    v->jctx.storage.cache_bytes = (uint32_t)(ZP_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->jctx.storage.cluster_scratch = v->st_scratch;
    v->jctx.storage.cluster_scratch_bytes = ZP_CLUSTER;
    v->jctx.scratch = v->jscratch;
    v->jctx.scratch_bytes = ZP_SCRATCH;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = ZP_CLUSTER;
    o.root_cluster = root_cluster;
    rc = stfs_journal_open(&v->jctx, &o);
    if (rc == STFS_OK) {
        v->opened = 1;
    }
    return rc;
}

/* ==========================================================================
 * 2. 测试侧**独立复算**：簇 → LBA，以及"划分是否落在数据区内"的判据
 * ========================================================================== */

static uint64_t zp_cluster_lba(const stfs_st_geometry_t *g, uint32_t cluster)
{
    uint64_t csz = (uint64_t)g->cluster_size / 512u;
    uint64_t base = 0u;
    uint32_t i;

    for (i = 0u; i < g->segment_count; i++) {
        uint64_t n = g->segments[i].sectors / csz;
        if ((uint64_t)cluster < base + n) {
            return g->segments[i].start_lba + ((uint64_t)cluster - base) * csz;
        }
        base += n;
    }
    return 0u; /* 越界 ⇒ 0（调用方据此判红） */
}

static uint64_t zp_total_clusters(const stfs_st_geometry_t *g)
{
    uint64_t csz = (uint64_t)g->cluster_size / 512u;
    uint64_t total = 0u;
    uint32_t i;

    for (i = 0u; i < g->segment_count; i++) {
        total += g->segments[i].sectors / csz;
    }
    return total;
}

/**
 * 判据："这张划分**恰好覆盖整个数据区**，且**每片首簇都在数据区内**"。
 *
 * 后者就是"**区域边界不得被当成可写区域**"的可复算形式：片首若落进
 * 兼容区 / 主总账 / 引导表 / 事件区 / 借用区（LBA < `STFS_STORAGE_DEFAULT_DATA_START_LBA`）
 * 或压根映射不出 LBA（越界），本判据返回 0。
 */
static int zp_plan_inside_data(const stfs_st_geometry_t *g, const stfs_st_zone_t *z,
                               uint32_t n)
{
    uint64_t expect = 0u;
    uint32_t i;

    if (n == 0u) {
        return 0;
    }
    for (i = 0u; i < n; i++) {
        if ((uint64_t)z[i].start_cluster != expect || z[i].clusters == 0u) {
            return 0; /* 不连续 / 空片 */
        }
        if (zp_cluster_lba(g, z[i].start_cluster) <
            (uint64_t)STFS_STORAGE_DEFAULT_DATA_START_LBA) {
            return 0; /* 片首落在元数据区（或越界） */
        }
        expect += (uint64_t)z[i].clusters;
    }
    return (expect == zp_total_clusters(g)) ? 1 : 0;
}

static void zp_zones_of(const stfs_st_zone_t *plan, stfs_journal_zone_t *out, uint32_t n,
                        uint32_t cap)
{
    uint32_t i;

    if (cap > 0u) {
        memset(out, 0, sizeof(stfs_journal_zone_t) * cap);
    }
    for (i = 0u; i < n && i < cap; i++) {
        out[i].start_cluster = plan[i].start_cluster;
        out[i].clusters = plan[i].clusters;
    }
}

/* ==========================================================================
 * 3. 用例本体
 * ========================================================================== */

/* 区域 0 的根（与 test_shard_partial.c 同一摆放；分片恢复只需要一个根） */
#define ZP_ROOT 16u

static void zp_test_zone_plan_consume(void)
{
    zp_vol_t v;
    stfs_st_geometry_t geom;
    stfs_st_zone_t plan[STFS_JOURNAL_REGION_MAX];
    stfs_journal_zone_t hand[3];
    stfs_region_report_t rep;
    uint32_t n = 0u;
    uint32_t i;

    printf("W2 消费侧：区域划分归 30（stfs_st_zone_plan）⇒ 50 登记并复算一致；"
           "几何压住元数据 ⇒ 入口必报错\n");

    if (!zp_vol_init(&v)) {
        ZP_CHECK(0, "测试卷初始化失败");
        return;
    }
    if (zp_vol_open(&v, ZP_ROOT) != STFS_OK) {
        ZP_CHECK(0, "日志层打开失败");
        zp_vol_release(&v);
        return;
    }
    geom = v.jctx.storage.geometry; /* open 已解析并回填几何 */

    /* —— ① 消费 30 的划分：登记成功，且与测试侧独立复算一致 —— */
    ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry(&v.jctx,
                                                        STFS_STORAGE_ZONE_DEFAULT_COUNT),
                  STFS_OK, "按几何登记区域表（三档）");
    ZP_CHECK_EQ_U(stfs_st_zone_plan(&geom, STFS_STORAGE_ZONE_DEFAULT_COUNT, plan,
                                    STFS_JOURNAL_REGION_MAX, &n),
                  STFS_OK, "同一几何上直接取 30 的划分");
    ZP_CHECK_EQ_U(n, STFS_STORAGE_ZONE_DEFAULT_COUNT, "划分片数 = 3（外/中/内圈）");
    ZP_CHECK_EQ_U(zp_plan_inside_data(&geom, plan, n), 1u,
                  "判据（正方向）：划分恰好覆盖数据区，且每片首簇都在数据区内");
    for (i = 0u; i < n; i++) {
        printf("W2 zone_plan: zone[%u] 簇 [%u, %u) ⇒ 起始 LBA %llu（数据区起点 %u）\n",
               (unsigned)i, (unsigned)plan[i].start_cluster,
               (unsigned)(plan[i].start_cluster + plan[i].clusters),
               (unsigned long long)zp_cluster_lba(&geom, plan[i].start_cluster),
               (unsigned)STFS_STORAGE_DEFAULT_DATA_START_LBA);
    }
    /* 50 的入口必须接受**同一张**划分（两包对同一几何的结论一致） */
    {
        stfs_journal_zone_t as_journal[STFS_JOURNAL_REGION_MAX];
        zp_zones_of(plan, as_journal, n, STFS_JOURNAL_REGION_MAX);
        ZP_CHECK_EQ_U(stfs_journal_zone_table_verify(as_journal, n), STFS_OK,
                      "30 给的划分通过 50 的自洽校验（两包结论一致）");
    }
    /* 登记后三片都可询问；第 4 片不存在 */
    for (i = 0u; i < STFS_STORAGE_ZONE_DEFAULT_COUNT; i++) {
        memset(&rep, 0, sizeof(rep));
        rep.struct_size = (uint32_t)sizeof(rep);
        ZP_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, i, &rep), STFS_OK,
                      "登记后可按片询问（分片恢复可调用）");
        ZP_CHECK_EQ_U(rep.region_count, STFS_STORAGE_ZONE_DEFAULT_COUNT,
                      "报告里的区域数与登记一致");
        ZP_CHECK_EQ_U(rep.region_readable, 1u, "刚登记的片默认声明可读");
    }
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    ZP_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx,
                                              STFS_STORAGE_ZONE_DEFAULT_COUNT, &rep),
                  STFS_ERR_INVALID_ARG, "第 4 片不存在（不猜、不越界）");

    /* —— ② 负对照（能红）：区域表与几何不一致 ⇒ 自洽校验必须报错 —— */
    {
        stfs_journal_zone_t bad[STFS_JOURNAL_REGION_MAX];
        stfs_journal_zone_t dummy[STFS_JOURNAL_REGION_MAX];

        zp_zones_of(plan, bad, n, STFS_JOURNAL_REGION_MAX);
        /* ① 有缝（把中间一片往前挪，留下空洞） */
        bad[1].start_cluster =
            (stfs_cluster_t)((uint64_t)bad[0].start_cluster + bad[0].clusters + 1u);
        ZP_CHECK_EQ_U(stfs_journal_zone_table_verify(bad, n), STFS_ERR_INVALID_ARG,
                      "负对照：区域表**有缝**（不是划分）⇒ 必红");
        /* ② 首片不从 0 起 */
        zp_zones_of(plan, bad, n, STFS_JOURNAL_REGION_MAX);
        bad[0].start_cluster = 1u;
        ZP_CHECK_EQ_U(stfs_journal_zone_table_verify(bad, n), STFS_ERR_INVALID_ARG,
                      "负对照：区域表首片不从 0 起 ⇒ 必红");
        /* ③ 空片 */
        zp_zones_of(plan, bad, n, STFS_JOURNAL_REGION_MAX);
        bad[1].clusters = 0u;
        ZP_CHECK_EQ_U(stfs_journal_zone_table_verify(bad, n), STFS_ERR_INVALID_ARG,
                      "负对照：空片不是合法的零长度片 ⇒ 必红");
        /* ③' **末片**为空：起点恰好接前一片（连续性满足）⇒ 唯一能抓住它的就是"空片"这一条。
         *     缺了这一条判据的实现会放行 ⇒ 本断言变红。 */
        zp_zones_of(plan, bad, n, STFS_JOURNAL_REGION_MAX);
        bad[2].start_cluster =
            (stfs_cluster_t)((uint64_t)bad[0].clusters + (uint64_t)bad[1].clusters);
        bad[2].clusters = 0u;
        ZP_CHECK_EQ_U(stfs_journal_zone_table_verify(bad, n), STFS_ERR_INVALID_ARG,
                      "负对照：末片为空（连续性仍满足）⇒ 必须由『空片』判据抓住");
        /* ④ 片数与容量越界 */
        ZP_CHECK_EQ_U(stfs_journal_zone_table_verify(NULL, 1u), STFS_ERR_INVALID_ARG,
                      "空指针必须被拒");
        memset(dummy, 0, sizeof(dummy));
        ZP_CHECK_EQ_U(stfs_journal_zone_table_verify(dummy, 0u), STFS_ERR_INVALID_ARG,
                      "片数 0 必须被拒");
        ZP_CHECK_EQ_U(stfs_journal_zone_table_verify(dummy,
                                                     STFS_JOURNAL_REGION_MAX + 1u),
                      STFS_ERR_INVALID_ARG, "片数超出区域表容量必须被拒");
    }

    /* —— ③ 负对照（能红）：几何压住元数据 ⇒ 30 拒绝、50 原样上抛且**什么都不登记** —— */
    {
        stfs_st_geometry_t bad_geom = geom;
        stfs_st_zone_t p2[STFS_JOURNAL_REGION_MAX];
        uint32_t got = 7u;

        bad_geom.segments[0].start_lba = 0u; /* 压住兼容区 + 主总账 + 引导表 + 事件区 */
        ZP_CHECK_EQ_U(stfs_st_zone_plan(&bad_geom, 3u, p2, STFS_JOURNAL_REGION_MAX, &got),
                      STFS_ERR_INVALID_ARG,
                      "负对照②：几何压住元数据 ⇒ 30 必须拒绝划分（不返回『差不多』的划分）");
        ZP_CHECK_EQ_U(got, 0u, "被拒时不得回填片数");
        ZP_CHECK_EQ_U(zp_plan_inside_data(&bad_geom, p2, 3u), 0u,
                      "负对照②：测试侧判据对这张几何返回 0（判据不恒真）");
    }
    {
        zp_vol_t w;
        stfs_region_report_t r2;

        if (zp_vol_init(&w) && zp_vol_open(&w, ZP_ROOT) == STFS_OK) {
            w.jctx.storage.geometry.segments[0].start_lba = 0u; /* 压住元数据 */
            ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry(&w.jctx, 3u),
                          STFS_ERR_INVALID_ARG,
                          "负对照②：几何压住元数据 ⇒ 50 的入口必须报错（原样上抛，不夹取）");
            memset(&r2, 0, sizeof(r2));
            r2.struct_size = (uint32_t)sizeof(r2);
            ZP_CHECK_EQ_U(stfs_journal_recover_region(&w.jctx, 0u, &r2),
                          STFS_ERR_INVALID_ARG,
                          "负对照②：失败的登记**什么都不登记**（不留半张表）");
            zp_vol_release(&w);
        } else {
            ZP_CHECK(0, "负对照②的独立卷打开失败");
        }
    }

    /* —— ④ 既有能力保留：调用方**显式传入**区域表仍然可用 —— */
    memset(hand, 0, sizeof(hand));
    hand[0].start_cluster = 16u;
    hand[0].clusters = 48u;
    hand[1].start_cluster = 200u;
    hand[1].clusters = 48u;
    hand[2].start_cluster = 400u;
    hand[2].clusters = 48u;
    ZP_CHECK_EQ_U(stfs_journal_zone_table_verify(hand, 3u), STFS_ERR_INVALID_ARG,
                  "新判据对「随手挑几段」式的表拒收（首片不从 0 起）——几何划分才过");
    {
        uint8_t readable[3];

        readable[0] = 1u;
        readable[1] = 1u;
        readable[2] = 1u;
        /* 既有入口 `stfs_journal_region_set()` **一字未改**：仍收"显式区域表"，
           **不做**几何一致性校验（既有用例与真机取证依赖的就是这个能力）。 */
        ZP_CHECK_EQ_U(stfs_journal_region_set(&v.jctx, hand, readable, 3u), STFS_OK,
                      "既有入口（显式传入区域表）保留可用");
        memset(&rep, 0, sizeof(rep));
        rep.struct_size = (uint32_t)sizeof(rep);
        ZP_CHECK_EQ_U(stfs_journal_recover_region(&v.jctx, 0u, &rep), STFS_OK,
                      "显式区域表登记后分片恢复仍可调用");
        ZP_CHECK_EQ_U(rep.region_count, 3u, "显式区域表的片数原样生效");
    }

    /* —— ⑤ 入参纪律 —— */
    ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry(NULL, 3u), STFS_ERR_INVALID_ARG,
                  "空上下文必须被拒");
    ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry(&v.jctx, 0u),
                  STFS_ERR_INVALID_ARG, "片数 0 必须被拒");
    ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry(&v.jctx,
                                                        STFS_JOURNAL_REGION_MAX + 1u),
                  STFS_ERR_INVALID_ARG, "片数超出区域表容量必须被拒");

    printf("W2 PASS (消费 30 的划分 + 每片首簇落在数据区内；"
           "区域表与几何不一致在入口报错；显式传入能力保留)\n");
    zp_vol_release(&v);
}

/* ==========================================================================
 * 4. 入口（无 main；由 test_main.c 的 main 调用）
 * ========================================================================== */

/* ══ B5 驱动零包内头：不透明内存也能登记区域表（几何只从 jctx_mem 来） ══
 *
 * 为什么需要这条：B5 之后驱动对包内头零 include，只有一块按 stfs_journal_ctx_bytes()
 * 分配的不透明内存 ⇒ 类型化签名 region_set_from_geometry(ctx, n) 签名上就调不到，
 * AC-50.11「片内部分坏道只丢该片」的登记能力在生产上是死的（只有 B0 与 tools 在登记）。
 *
 * 判据两条（维护者要的负对照在②）：
 *   ① 合法几何 ⇒ _ex 登记成功，且从同一块内存读回的 region_count 非 0（= 三片）；
 *   ② 几何压住元数据 ⇒ 入口必须报错，且表不动（再问一次仍是「没有表」）。
 * 全程只把 jctx_mem + jctx_bytes 交给入口 —— 不传类型化指针、不传几何参数。
 */
static void zp_test_opaque_geometry(void)
{
    zp_vol_t v;
    zp_vol_t w;
    uint8_t *blob;
    uint32_t need;
    uint32_t i;
    stfs_region_report_t before[STFS_STORAGE_ZONE_MAX];
    stfs_region_report_t after[STFS_STORAGE_ZONE_MAX];
    stfs_region_report_t rep;

    /* ══ ① zone_count == 0 ⇒ 库内默认片数（片数策略收在 50，不让驱动各填一份） ══ */
    if (!zp_vol_init(&v)) {
        ZP_CHECK(0, "① 卷初始化失败");
        return;
    }
    if (zp_vol_open(&v, ZP_ROOT) != STFS_OK) {
        ZP_CHECK(0, "① 日志层打开失败");
        zp_vol_release(&v);
        return;
    }
    need = stfs_journal_ctx_bytes(v.jctx.cluster_size);
    blob = (uint8_t *)malloc((size_t)need);
    if (need == 0u || blob == NULL) {
        ZP_CHECK(0, "① 测试块分配失败");
        zp_vol_release(&v);
        return;
    }
    memset(blob, 0, (size_t)need);
    memcpy(blob, &v.jctx, sizeof(stfs_journal_context_t));
    ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry_ex(blob, need, 0u), STFS_OK,
                  "① zone_count == 0 ⇒ 按库内默认片数登记（不是「不分片」）");
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    ZP_CHECK_EQ_U(stfs_journal_recover_region((stfs_journal_context_t *)blob, 0u, &rep), STFS_OK,
                  "① 登记后能按片询问");
    ZP_CHECK_EQ_U(rep.region_count, STFS_STORAGE_ZONE_DEFAULT_COUNT,
                  "① region_count == 默认片数 3（真登记了，不是静默 0）");
    ZP_CHECK(rep.region_count > 0u, "① region_count > 0（证明不是「成功了但没表」）");
    free(blob);
    zp_vol_release(&v);

    /* ══ ② 显式非法片数 / 几何压住元数据 ⇒ 报错，且表逐片不动 ══ */
    if (!zp_vol_init(&w)) {
        ZP_CHECK(0, "② 卷初始化失败");
        return;
    }
    if (zp_vol_open(&w, ZP_ROOT) != STFS_OK) {
        ZP_CHECK(0, "② 日志层打开失败");
        zp_vol_release(&w);
        return;
    }
    need = stfs_journal_ctx_bytes(w.jctx.cluster_size);
    blob = (uint8_t *)malloc((size_t)need);
    if (need == 0u || blob == NULL) {
        ZP_CHECK(0, "② 测试块分配失败");
        zp_vol_release(&w);
        return;
    }
    memset(blob, 0, (size_t)need);
    memcpy(blob, &w.jctx, sizeof(stfs_journal_context_t));
    /* 基线：先登记一张合法表（「不动」必须有可观测基线）。 */
    ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry_ex(blob, need,
                                                           STFS_STORAGE_ZONE_DEFAULT_COUNT),
                  STFS_OK, "② 基线：合法几何登记成功");
    for (i = 0u; i < STFS_STORAGE_ZONE_DEFAULT_COUNT; i++) {
        memset(&before[i], 0, sizeof(before[i]));
        before[i].struct_size = (uint32_t)sizeof(before[i]);
        ZP_CHECK_EQ_U(stfs_journal_recover_region((stfs_journal_context_t *)blob, i, &before[i]),
                      STFS_OK, "② 失败前逐片读一次");
    }

    /* ②-a 显式非法片数：> MAX ⇒ 报错（1 片是 30 的区间下界，合法，不在此列）。 */
    ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry_ex(blob, need,
                                                           (uint32_t)STFS_STORAGE_ZONE_MAX + 1u),
                  STFS_ERR_INVALID_ARG, "②-a 片数 > MAX ⇒ INVALID_ARG");
    /* ②-b 几何压住元数据 ⇒ 30 拒绝、原样上抛。 */
    ((stfs_journal_context_t *)blob)->storage.geometry.segments[0].start_lba = 0u;
    ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry_ex(blob, need,
                                                           STFS_STORAGE_ZONE_DEFAULT_COUNT),
                  STFS_ERR_INVALID_ARG,
                  "②-b 几何压住元数据 ⇒ 入口必须报错（原样上抛，不夹取）");

    /* 失败之后再逐片读一次：region_count 与每片 region_readable 必须逐项相同。 */
    for (i = 0u; i < STFS_STORAGE_ZONE_DEFAULT_COUNT; i++) {
        memset(&after[i], 0, sizeof(after[i]));
        after[i].struct_size = (uint32_t)sizeof(after[i]);
        ZP_CHECK_EQ_U(stfs_journal_recover_region((stfs_journal_context_t *)blob, i, &after[i]),
                      STFS_OK, "② 失败后逐片读一次（表还在）");
        ZP_CHECK_EQ_U(after[i].region_count, before[i].region_count,
                      "② 表不动：region_count 逐片相同");
        ZP_CHECK_EQ_U(after[i].region_readable, before[i].region_readable,
                      "② 表不动：region_readable 逐片相同");
        ZP_CHECK_EQ_U(after[i].region_index, before[i].region_index,
                      "② 表不动：region_index 逐片相同");
    }
    /* 边界（钉住，防将来被顺手收窄）：1 片是 30 的合法下界，本层不擅自判非法。 */
    {
        zp_vol_t z;
        uint8_t *zb;
        if (zp_vol_init(&z) && zp_vol_open(&z, ZP_ROOT) == STFS_OK) {
            need = stfs_journal_ctx_bytes(z.jctx.cluster_size);
            zb = (uint8_t *)malloc((size_t)need);
            if (need == 0u || zb == NULL) {
                ZP_CHECK(0, "② 边界：测试块分配失败");
            } else {
                memset(zb, 0, (size_t)need);
                memcpy(zb, &z.jctx, sizeof(stfs_journal_context_t));
                ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry_ex(zb, need, 1u), STFS_OK,
                              "② 边界：1 片是合法下界（30 的区间 [1, MAX]），本层不擅自收窄");
                free(zb);
            }
            zp_vol_release(&z);
        } else {
            ZP_CHECK(0, "② 边界：独立卷打开失败");
        }
    }
    /* 闸门负对照：NULL。 */
    ZP_CHECK_EQ_U(stfs_journal_region_set_from_geometry_ex(NULL, need, 0u),
                  STFS_ERR_INVALID_ARG, "② 闸门：NULL ⇒ INVALID_ARG");
    free(blob);
    zp_vol_release(&w);
}

/* ══ 定长越界写判据（2026-11-13）：append_chain 的 out_slot 是**数组** ══
 *
 * 回归的真 bug（2026-11-13 PURE50 AV 的根因）：`out_slot` 的契约是**数组**，
 * 长度必须 = count；调用方只给一个 `uint32_t` 时，批量实现会往它后面多写
 * (count-1) 个 u32 ⇒ 砸调用方**返回地址**。现场特征（实测）：
 *   · 只在 -O1/-O2 崩、-O0 全绿；
 *   · 只从**非 main 帧**调用才崩（从 main 调时多写的字节落在死区）；
 *   · 多写的内容恰是 `first_slot + i`。
 * ⇒ 本用例把**正确形状**钉住：传 `uint32_t slots[count]`，并在数组**之后**贴哨兵；
 *   既能验「槽位单调 +1」，也能抓「写超过 count」的回归。套件按 -O0/-O2 **两档**跑。
 */
static void zp_test_append_chain_slot_array(void)
{
    zp_vol_t v;
    struct {
        uint32_t slot[5];   /* 契约：能放 count 个 u32 */
        uint32_t guard_lo;  /* 紧贴数组之后 */
        uint64_t guard_hi;
    } probe;
    uint8_t hb[ZP_PAYLOAD];
    stfs_journal_head_init_options_t hi;
    stfs_journal_payload_link_t lk[5];
    uint32_t i;

    if (!zp_vol_init(&v) || zp_vol_open(&v, ZP_ROOT) != STFS_OK) {
        ZP_CHECK(0, "append_chain 槽位数组：卷打开失败");
        return;
    }
    memset(&hi, 0, sizeof(hi));
    hi.struct_size = (uint32_t)sizeof(hi);
    hi.layer = STFS_JOURNAL_LAYER_TOP;
    hi.folder_id = 100u;
    hi.log_clusters = 2u;
    hi.entry_area_clusters = 1u;
    hi.data_cluster = 1u;
    hi.data_clusters = 1u;
    hi.generation = 1u;
    ZP_CHECK_EQ_U(stfs_journal_head_init(hb, ZP_PAYLOAD, &hi), STFS_OK,
                  "append_chain 槽位数组：建头记录");
    ZP_CHECK_EQ_U(stfs_journal_head_write(&v.jctx, ZP_ROOT, hb, ZP_PAYLOAD), STFS_OK,
                  "append_chain 槽位数组：头记录落盘");

    for (i = 0u; i < 5u; i++) { lk[i].value = 100u + i; lk[i].tag = 1u + i; }
    for (i = 0u; i < 5u; i++) { probe.slot[i] = 0xFFFFFFFFu; }
    probe.guard_lo = 0xC0FFEE01u;
    probe.guard_hi = 0xC0FFEE0102030405ull;
    ZP_CHECK_EQ_U(stfs_journal_payload_link_append_chain(&v.jctx, ZP_ROOT, lk, 5u, probe.slot),
                  STFS_OK, "append_chain：整链一次提交（count=5，槽位数组）");
    for (i = 0u; i < 5u; i++) {
        ZP_CHECK_EQ_U(probe.slot[i], probe.slot[0] + i,
                      "append_chain：out_slot[i] == out_slot[0] + i（链序单调）");
    }
    ZP_CHECK_EQ_U(probe.guard_lo, 0xC0FFEE01u,
                  "append_chain：数组之后 4 B 哨兵未动（没写超过 count）");
    ZP_CHECK_EQ_U(probe.guard_hi, 0xC0FFEE0102030405ull,
                  "append_chain：数组之后 8..16 B 哨兵未动");
    zp_vol_release(&v);
}

int stfs_zone_plan_checks(void)
{
    return g_zp_checks;
}

int stfs_run_zone_plan_tests(void)
{
    g_zp_checks = 0;
    g_zp_fails = 0;
    printf("--- 50-D：W2 区域划分的消费侧（划分归 30，50 只消费）---\n");
    zp_test_zone_plan_consume();
    printf("--- 50-D 追加：几何登记的 _ex 形态（驱动只持不透明 ctx）---\n");
    zp_test_opaque_geometry();
    printf("--- 50-D 追加：append_chain 槽位数组契约（定长越界写回归）---\n");
    zp_test_append_chain_slot_array();
    printf("  （50-D 区域划分：检查 %d 项，失败 %d 项）\n", g_zp_checks, g_zp_fails);
    return g_zp_fails;
}
