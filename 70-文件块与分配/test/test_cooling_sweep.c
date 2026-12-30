/*
 * test/test_cooling_sweep.c — 包 70 · WP2.2 **到期驱动器**（cooling sweeper）用例
 *
 * 本文件**不提供 main**：唯一运行器在 test_reserve_grow.c。
 * 提供两个入口：
 *   - `stfs_run_cooling_tests()` 跑 WP2.2，打印 `WP2.2 ... PASS/FAIL`，返回失败条数；
 *   - `stfs_cooling_checks()` 返回本文件的检查条数（让运行器的 `checks=` 不漏报）。
 *
 * 判据的牙（每条都配会红的负对照，故意让「漏实现」当场变红）：
 *   · **到期桶扫描正确**：到期前 sweep 必须一个簇都不放（早放 ⇒ 必红）；到期后必须整批
 *     回 FREE，且用 `stfs_blk_alloc_states()` 独立复核（只看自己的计数会自证）。
 *   · **增量不重不漏**：一次 pin 200 条、单轮预算 128 ⇒ 必须两轮放完，且
 *     `freed_intervals == 200`（重复扫 ⇒ 计数偏大或 pinned 下溢；漏扫 ⇒ 放不完）。
 *   · **trim 三态**：PENDING / TIMEOUT ⇒ 一个簇都不放且记 defer；DISABLED / DONE ⇒ 放。
 *     （把「没完成」当「完成」⇒ 前两条必红。）
 *   · **合并 + 幂等**：相邻同到期并成一条；重复登记同一区间不得再占一条。
 *   · **表满不是泄漏**：第 N+1 条必须 `NO_SCRATCH` + `pin_full`，已入表的照样能放。
 *   · **释放失败**：非 NOT_HELD 失败 ⇒ 本轮收手、条目留表、`sink_fail` 记账、
 *     且 `stfs_cooling_sweep()` **仍返回 OK**（错误码不许变成卷的错误）。
 *   · **NOT_HELD** ⇒ 条目移出表并记 `dropped`（留着只会每轮重试一次永远失败）。
 *
 * 纪律：本文件在 test/ 内，允许使用 <stdio.h>；无动态分配；无运行期断言。
 * 口径：时间值一律是**同机相对量**，只作为**入参**与阈值比较，不是跨机绝对值。
 */

#include <stdio.h>
#include <stdint.h>

#include "../stfs_block_alloc.h"

/* ── 小几何（表容量 64 条：total/1024 = 0 ⇒ 夹到 ENTRY_MIN） ─────────── */
#define TC_SMALL_TOTAL 256u
#define TC_SMALL_SCRATCH STFS_BLK_ALLOC_SCRATCH_BYTES((uint64_t)TC_SMALL_TOTAL)

/* ── 大几何（表容量 256 条：total/1024 = 256）───────────────────────── */
#define TC_BIG_TOTAL 262144u
#define TC_BIG_SCRATCH STFS_BLK_ALLOC_SCRATCH_BYTES((uint64_t)TC_BIG_TOTAL)

/* arena 上界：两种几何都要装得下（大几何 = 128 + 256 + 256*32 = 8576 B）。 */
#define TC_ARENA_BYTES 16384u

static uint8_t  g_scratch_small[TC_SMALL_SCRATCH];
static uint8_t  g_scratch_big[TC_BIG_SCRATCH];
static uint64_t g_ctx_small[256];
static uint64_t g_ctx_big[256];
static uint64_t g_arena[TC_ARENA_BYTES / 8u];

#define TC_CTX_SMALL ((stfs_blk_alloc_ctx_t *)(void *)g_ctx_small)
#define TC_CTX_BIG   ((stfs_blk_alloc_ctx_t *)(void *)g_ctx_big)

static unsigned g_checks = 0u;
static unsigned g_fails  = 0u;

static void chk(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        g_fails++;
        printf("  [fail] %s\n", what);
    }
}

/* 坏道判据替身：一律「好」且「查得到」（seal 的 R2 判据要它才肯收尾）。 */
static uint8_t tc_bad_fn(void *cookie, uint64_t cluster, uint8_t *out_bad)
{
    (void)cookie;
    (void)cluster;
    if (out_bad == NULL) { return 0u; }
    *out_bad = 0u;
    return 1u;
}

static void tc_zero(void *p, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++) { ((uint8_t *)p)[i] = 0u; }
}

/* 建一个**可用**的分配器（init → seal），几何全部由入参给。 */
static int tc_alloc_setup(stfs_blk_alloc_ctx_t *ctx, uint8_t *scratch, uint32_t scratch_bytes,
                          uint64_t total)
{
    stfs_blk_alloc_options_t o;

    tc_zero(&o, (uint32_t)sizeof(o));
    o.struct_size     = (uint32_t)sizeof(o);
    o.total_clusters  = total;
    o.first_cluster   = 0u;                 /* 首簇 = 0：绝对簇号 == 表内下标，便于断言 */
    o.cluster_size    = 4096u;
    o.scratch         = scratch;
    o.scratch_bytes   = scratch_bytes;
    o.flags           = 0u;
    o.rebuild_epoch   = 7u;
    o.is_bad_cluster  = tc_bad_fn;
    o.bad_cookie      = NULL;
    if (stfs_blk_alloc_init(ctx, &o) != STFS_BLK_OK) { return 0; }
    return (stfs_blk_alloc_seal(ctx) == STFS_BLK_OK) ? 1 : 0;
}

/* 独立复核：这段簇是不是全 FREE（只看自己的计数会自证）。 */
static int tc_all_free(stfs_blk_alloc_ctx_t *ctx, uint64_t first, uint32_t count)
{
    stfs_cluster_state_t st[64];
    uint32_t i;

    if (count > 64u) { return 0; }
    if (stfs_blk_alloc_states(ctx, first, count, st) != STFS_BLK_OK) { return 0; }
    for (i = 0u; i < count; i++) {
        if (st[i] != STFS_CLUSTER_FREE) { return 0; }
    }
    return 1;
}

static int tc_any_used(stfs_blk_alloc_ctx_t *ctx, uint64_t first, uint32_t count)
{
    stfs_cluster_state_t st[64];
    uint32_t i;

    if (count > 64u) { return 0; }
    if (stfs_blk_alloc_states(ctx, first, count, st) != STFS_BLK_OK) { return 0; }
    for (i = 0u; i < count; i++) {
        if (st[i] != STFS_CLUSTER_FREE) { return 1; }
    }
    return 0;
}

/* sweep 的 out 必须由调用方填 struct_size（布局契约）。 */
static void tc_diag_zero(stfs_cooling_sweep_diag_t *d)
{
    tc_zero(d, (uint32_t)sizeof(*d));
    d->struct_size = (uint32_t)sizeof(*d);
}

static int tc_cool_init(uint64_t total, uint64_t bucket_ms, uint64_t idle)
{
    return (int)stfs_cooling_pending_init(g_arena, (uint64_t)TC_ARENA_BYTES, total,
                                          bucket_ms, idle);
}

/* ══════════════════════════════════════════════════════════════════════
 * ① 到期桶扫描正确：到期前一个都不放，到期后整批回 FREE
 * ══════════════════════════════════════════════════════════════════════ */
static void tc_case_bucket_due(void)
{
    stfs_cooling_sweep_diag_t d;
    stfs_cluster_state_t st1;
    uint64_t a = 0u, b = 0u, c = 0u, e = 0u;
    unsigned before = g_fails;

    chk(tc_alloc_setup(TC_CTX_SMALL, g_scratch_small, (uint32_t)TC_SMALL_SCRATCH,
                       (uint64_t)TC_SMALL_TOTAL) != 0, "① 分配器 init+seal 成功");
    chk(tc_cool_init((uint64_t)TC_SMALL_TOTAL, 1000u, 5000u) == (int)STFS_BLK_OK,
        "① 到期表 init 成功");
    /* 表容量公式：256 簇 ⇒ 夹到 ENTRY_MIN = 64 条 */
    chk(stfs_cooling_pending_entries((uint64_t)TC_SMALL_TOTAL) == (uint64_t)STFS_COOLING_ENTRY_MIN,
        "① 小几何容量 = ENTRY_MIN");
    chk(stfs_cooling_pending_bytes((uint64_t)TC_SMALL_TOTAL) < (uint64_t)TC_ARENA_BYTES,
        "① 小几何 arena 装得下");

    /* 四个**真的被持有**的区间：reserve 之后码表是 RESERVED，release 才可能成功 */
    chk(stfs_blk_alloc_reserve(TC_CTX_SMALL, 8u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &a) == STFS_BLK_OK,
        "① reserve #1");
    chk(stfs_blk_alloc_reserve(TC_CTX_SMALL, 8u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &b) == STFS_BLK_OK,
        "① reserve #2");
    chk(stfs_blk_alloc_reserve(TC_CTX_SMALL, 8u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &c) == STFS_BLK_OK,
        "① reserve #3");
    chk(stfs_blk_alloc_reserve(TC_CTX_SMALL, 8u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &e) == STFS_BLK_OK,
        "① reserve #4");

    /* 入表：冷却期 5000、now 依次 0/1/2/3 ⇒ 到期 5000/5001/5002/5003（同一个桶、不同到期）。
     * 为什么故意错开 1 ms：**相邻且同到期会合并成一条**（那是设计），而本组要判的是「4 条各自
     * 到期」⇒ 用不同到期把合并排除掉，条数判据才有牙。 */
    chk(stfs_cooling_pending_pin(g_arena, a, 8u, 0u) == STFS_BLK_OK, "① pin #1");
    chk(stfs_cooling_pending_pin(g_arena, b, 8u, 1u) == STFS_BLK_OK, "① pin #2");
    chk(stfs_cooling_pending_pin(g_arena, c, 8u, 2u) == STFS_BLK_OK, "① pin #3");
    chk(stfs_cooling_pending_pin(g_arena, e, 8u, 3u) == STFS_BLK_OK, "① pin #4");

    tc_diag_zero(&d);
    chk(stfs_cooling_pending_diag(g_arena, &d) == STFS_BLK_OK, "① diag 可读");
    chk(d.pinned == 4u && d.pinned_clusters == 32u, "① 入表 4 条 / 32 簇");

    /* 到期前（4999 < 5000）：**一个簇都不许放** */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 4999u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d)
        == STFS_BLK_OK, "① 到期前 sweep 返回 OK");
    chk(d.freed_clusters == 0u && d.freed_intervals == 0u, "① 到期前一个都没放（不早放）");
    chk(d.scanned == 0u, "① 到期前整槽跳过（扫描量 0）");
    chk(d.pinned == 4u, "① 到期前表里还是 4 条");
    chk(tc_any_used(TC_CTX_SMALL, a, 8u) != 0, "① 到期前码表仍是被占用的");

    /* 到期（now = 5003 ≥ 最后一条的 5003）：整批放掉 */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 5003u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d)
        == STFS_BLK_OK, "① 到期 sweep 返回 OK");
    chk(d.freed_intervals == 4u, "① 到期放掉 4 条");
    chk(d.freed_clusters == 32u, "① 到期放掉 32 簇");
    chk(d.pinned == 0u && d.pinned_clusters == 0u, "① 表已清空");
    chk(tc_all_free(TC_CTX_SMALL, a, 8u) != 0, "① #1 码表真回 FREE（独立复核）");
    chk(tc_all_free(TC_CTX_SMALL, e, 8u) != 0, "① #4 码表真回 FREE（独立复核）");

    /* 重复释放不可能：同一区间再 release 必须 NOT_HELD（sweeper 不会二次放） */
    chk(stfs_blk_alloc_release(TC_CTX_SMALL, a, 8u) == STFS_BLK_ERR_NOT_HELD,
        "① 已放过的区间再 release ⇒ NOT_HELD（不会双放）");
    (void)st1;
    printf("WP2.2 ① 到期桶扫描 %s\n", (g_fails == before) ? "PASS" : "FAIL");
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 增量不重不漏：200 条 / 单轮预算 128 ⇒ 两轮放完，计数恰好 200
 * ══════════════════════════════════════════════════════════════════════ */
static void tc_case_incremental(void)
{
    stfs_cooling_sweep_diag_t d;
    uint64_t cl[200];
    unsigned i;
    unsigned before = g_fails;
    unsigned ok = 1u;

    chk(tc_alloc_setup(TC_CTX_BIG, g_scratch_big, (uint32_t)TC_BIG_SCRATCH,
                       (uint64_t)TC_BIG_TOTAL) != 0, "② 大几何分配器 init+seal 成功");
    chk(tc_cool_init((uint64_t)TC_BIG_TOTAL, 1000u, 5000u) == (int)STFS_BLK_OK,
        "② 到期表 init 成功");
    chk(stfs_cooling_pending_entries((uint64_t)TC_BIG_TOTAL) == 256u, "② 大几何容量 = 256 条");
    chk(stfs_cooling_pending_bytes((uint64_t)TC_BIG_TOTAL) < (uint64_t)TC_ARENA_BYTES,
        "② 大几何 arena 装得下");

    for (i = 0u; i < 200u; i++) {
        if (stfs_blk_alloc_reserve(TC_CTX_BIG, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &cl[i])
            != STFS_BLK_OK) { ok = 0u; }
    }
    chk(ok != 0u, "② 200 次 reserve 全部成功");
    /* 每条 now 依次 +1 ⇒ 到期各不相同（5000..5199）⇒ **不会被合并**，条数判据才有牙。
     * 全部落在同一个桶（5000..5999 ⇒ 桶 5），所以仍然是一次「到期桶」的扫描。 */
    for (i = 0u; (i < 200u) && (ok != 0u); i++) {
        if (stfs_cooling_pending_pin(g_arena, cl[i], 1u, (uint64_t)i) != STFS_BLK_OK) { ok = 0u; }
    }
    chk(ok != 0u, "② 200 条全部入表");

    tc_diag_zero(&d);
    (void)stfs_cooling_pending_diag(g_arena, &d);
    chk(d.pinned == 200u && d.pinned_clusters == 200u, "② 表里 200 条 / 200 簇");

    /* 第 1 轮：预算 128 ⇒ 恰好放 128 条，剩 72 条 */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_BIG, 5200u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d)
        == STFS_BLK_OK, "② 第 1 轮 sweep OK");
    chk(d.freed_intervals == 128u, "② 第 1 轮恰好放 128 条（预算生效）");
    chk(d.scanned == 128u, "② 第 1 轮只检查了 128 条（增量，不是全扫）");
    chk(d.pinned == 72u, "② 第 1 轮后剩 72 条");

    /* 第 2 轮：剩下的 72 条一次放完 */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_BIG, 5200u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d)
        == STFS_BLK_OK, "② 第 2 轮 sweep OK");
    chk(d.freed_intervals == 200u, "② 两轮累计恰好 200 条（不重不漏）");
    chk(d.freed_clusters == 200u, "② 两轮累计恰好 200 簇");
    chk(d.pinned == 0u, "② 表已清空（没有残留）");

    /* 第 3 轮：空表 ⇒ 一个都不放、也不许重复计数 */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_BIG, 9000u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d)
        == STFS_BLK_OK, "② 第 3 轮 sweep OK");
    chk(d.freed_intervals == 200u && d.scanned == 200u, "② 第 3 轮不再动任何计数（不重复扫）");
    chk(d.runs == 3u, "② runs 累计 3");
    printf("WP2.2 ② 增量不重不漏 %s\n", (g_fails == before) ? "PASS" : "FAIL");
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ trim 四态：PENDING / TIMEOUT 不放，DISABLED / DONE 放
 * ══════════════════════════════════════════════════════════════════════ */
static void tc_case_trim(void)
{
    stfs_cooling_sweep_diag_t d;
    uint64_t a = 0u;
    unsigned before = g_fails;

    chk(tc_alloc_setup(TC_CTX_SMALL, g_scratch_small, (uint32_t)TC_SMALL_SCRATCH,
                       (uint64_t)TC_SMALL_TOTAL) != 0, "③ 分配器就绪");
    chk(tc_cool_init((uint64_t)TC_SMALL_TOTAL, 1000u, 5000u) == (int)STFS_BLK_OK, "③ 表 init");
    chk(stfs_blk_alloc_reserve(TC_CTX_SMALL, 16u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &a) == STFS_BLK_OK,
        "③ reserve 16 簇");
    chk(stfs_cooling_pending_pin(g_arena, a, 16u, 0u) == STFS_BLK_OK, "③ pin");

    /* trim 未完成 ⇒ 不翻回 FREE，记 defer */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 6000u, (uint32_t)STFS_COOLING_TRIM_PENDING, 0u, &d)
        == STFS_BLK_OK, "③ PENDING 时 sweep 仍返回 OK");
    chk(d.freed_clusters == 0u, "③ PENDING ⇒ 一个簇都不放");
    chk(d.defer_trim == 1u, "③ PENDING ⇒ 记 1 条推迟");
    chk(d.pinned == 1u, "③ PENDING ⇒ 条目留在表里");
    chk(tc_any_used(TC_CTX_SMALL, a, 16u) != 0, "③ PENDING ⇒ 码表仍被占用");

    /* trim 超时 ⇒ 同样不放（宁可泄漏也不放脏簇） */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 7000u, (uint32_t)STFS_COOLING_TRIM_TIMEOUT, 0u, &d)
        == STFS_BLK_OK, "③ TIMEOUT 时 sweep 仍返回 OK");
    chk(d.freed_clusters == 0u, "③ TIMEOUT ⇒ 一个簇都不放（保守）");
    chk(d.defer_trim == 2u, "③ TIMEOUT ⇒ defer 累计 2");
    chk(d.pinned == 1u, "③ TIMEOUT ⇒ 条目仍留在表里");

    /* 设备不支持 trim ⇒ 条件视为满足 ⇒ 放 */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 8000u, (uint32_t)STFS_COOLING_TRIM_DISABLED, 0u, &d)
        == STFS_BLK_OK, "③ DISABLED 时 sweep OK");
    chk(d.freed_clusters == 16u && d.freed_intervals == 1u, "③ DISABLED ⇒ 条件满足、真放 16 簇");
    chk(d.pinned == 0u, "③ DISABLED ⇒ 表已清空");
    chk(tc_all_free(TC_CTX_SMALL, a, 16u) != 0, "③ DISABLED ⇒ 码表真回 FREE");

    /* trim_state 越界 ⇒ BADARG，且一个簇都不动 */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 9000u, 4u, 0u, &d) == STFS_BLK_ERR_BADARG,
        "③ trim_state 越界 ⇒ BADARG");
    printf("WP2.2 ③ trim 四态 %s\n", (g_fails == before) ? "PASS" : "FAIL");
}

/* ══════════════════════════════════════════════════════════════════════
 * ④ 合并 + 幂等 + 表满
 * ══════════════════════════════════════════════════════════════════════ */
static void tc_case_merge_full(void)
{
    stfs_cooling_sweep_diag_t d;
    unsigned before = g_fails;
    unsigned i;

    /* 几何取 4096 簇：entries 仍是 clamp(4096/1024 = 4 → 64)（表满照样可测），
     * 但簇号空间够大 ⇒ 62 条互不相邻的探针与两条越界探针不会互相干扰。 */
    chk(tc_cool_init(4096u, 1000u, 5000u) == (int)STFS_BLK_OK, "④ 表 init（4096 簇几何）");
    /* 相邻 + 同到期 ⇒ 并成一条 */
    chk(stfs_cooling_pending_pin(g_arena, 0u, 8u, 0u) == STFS_BLK_OK, "④ pin [0,8)");
    chk(stfs_cooling_pending_pin(g_arena, 8u, 8u, 0u) == STFS_BLK_OK, "④ pin [8,16) 相邻");
    chk(stfs_cooling_pending_pin(g_arena, 16u, 8u, 0u) == STFS_BLK_OK, "④ pin [16,24) 相邻");
    tc_diag_zero(&d);
    (void)stfs_cooling_pending_diag(g_arena, &d);
    chk(d.pinned == 1u && d.pinned_clusters == 24u, "④ 三段相邻并成 1 条 / 24 簇");

    /* 重复登记同一区间 ⇒ 幂等（不再占一条） */
    chk(stfs_cooling_pending_pin(g_arena, 8u, 8u, 0u) == STFS_BLK_OK, "④ 重复 pin 同区间");
    tc_diag_zero(&d);
    (void)stfs_cooling_pending_diag(g_arena, &d);
    chk(d.pinned == 1u && d.pinned_clusters == 24u, "④ 重复 pin 幂等（条数/簇数不变）");

    /* 不相邻 ⇒ 另起一条 */
    chk(stfs_cooling_pending_pin(g_arena, 100u, 4u, 0u) == STFS_BLK_OK, "④ pin [100,104)");
    tc_diag_zero(&d);
    (void)stfs_cooling_pending_diag(g_arena, &d);
    chk(d.pinned == 2u && d.pinned_clusters == 28u, "④ 不相邻 ⇒ 2 条 / 28 簇");

    /* 表满：容量 64 条；再灌 62 条不相邻的单簇 ⇒ 满；第 65 条必须 NO_SCRATCH */
    for (i = 0u; i < 62u; i++) {
        uint64_t f = (uint64_t)(200u + i * 2u);
        (void)stfs_cooling_pending_pin(g_arena, f, 1u, 0u);
    }
    tc_diag_zero(&d);
    (void)stfs_cooling_pending_diag(g_arena, &d);
    chk(d.pinned == (uint64_t)STFS_COOLING_ENTRY_MIN, "④ 表已满（= ENTRY_MIN 条）");
    chk(stfs_cooling_pending_pin(g_arena, 1000u, 1u, 0u) == STFS_BLK_ERR_NO_SCRATCH,
        "④ 表满 ⇒ NO_SCRATCH（明确报，不静默丢）");
    tc_diag_zero(&d);
    (void)stfs_cooling_pending_diag(g_arena, &d);
    chk(d.pin_full == 1u, "④ pin_full 记账 1 次");
    chk(d.pinned == (uint64_t)STFS_COOLING_ENTRY_MIN, "④ 表满后条数不变");

    /* 区间越界（total_clusters 非 0 时）⇒ RANGE，不入表 */
    chk(stfs_cooling_pending_pin(g_arena, 5000u, 4u, 0u) == STFS_BLK_ERR_RANGE,
        "④ 首簇越界 ⇒ RANGE");
    chk(stfs_cooling_pending_pin(g_arena, 4000u, 200u, 0u) == STFS_BLK_ERR_RANGE,
        "④ 尾簇越界 ⇒ RANGE（不截断）");
    printf("WP2.2 ④ 合并/幂等/表满 %s\n", (g_fails == before) ? "PASS" : "FAIL");
}

/* ══════════════════════════════════════════════════════════════════════
 * ⑤ 释放失败 / NOT_HELD / oldest_ms / 重开新代次
 * ══════════════════════════════════════════════════════════════════════ */
static void tc_case_failures(void)
{
    stfs_cooling_sweep_diag_t d;
    unsigned before = g_fails;

    chk(tc_alloc_setup(TC_CTX_SMALL, g_scratch_small, (uint32_t)TC_SMALL_SCRATCH,
                       (uint64_t)TC_SMALL_TOTAL) != 0, "⑤ 分配器就绪");
    /* 表不设上界（total = 0）⇒ 可以入表一个分配器范围之外的区间 */
    chk(tc_cool_init(0u, 1000u, 5000u) == (int)STFS_BLK_OK, "⑤ 表 init（不校验上界）");
    chk(stfs_cooling_pending_pin(g_arena, 100000u, 4u, 0u) == STFS_BLK_OK, "⑤ 越界区间入表");

    /* 释放必然 RANGE ⇒ 本轮收手、条目留表、sink_fail 记账，但 sweep **返回 OK** */
    tc_diag_zero(&d);
    chk(stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 6000u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d)
        == STFS_BLK_OK, "⑤ 释放失败时 sweep 仍返回 OK（错误码不进卷状态）");
    chk(d.sink_fail == 1u, "⑤ sink_fail 记账 1 次");
    chk(d.freed_clusters == 0u, "⑤ 失败 ⇒ 一个簇都没放");
    chk(d.pinned == 1u, "⑤ 失败 ⇒ 条目留在表里（下一轮再来）");

    /* 再来一轮：仍然失败，但**不重复计数到 freed**（只累计 sink_fail） */
    tc_diag_zero(&d);
    (void)stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 7000u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d);
    chk(d.sink_fail == 2u && d.freed_clusters == 0u, "⑤ 第二轮同样只记 sink_fail");

    /* NOT_HELD：把一条**不是本会话持有**的区间入表 ⇒ 移出表 + dropped */
    chk(tc_cool_init((uint64_t)TC_SMALL_TOTAL, 1000u, 5000u) == (int)STFS_BLK_OK, "⑤ 重开新代次");
    tc_diag_zero(&d);
    (void)stfs_cooling_pending_diag(g_arena, &d);
    chk(d.pinned == 0u && d.runs == 0u, "⑤ 重开新代次 ⇒ 名单清空、计数归零");
    /* [10,14) 从未 reserve 过 ⇒ 码表是 FREE ⇒ release 报 NOT_HELD */
    chk(stfs_cooling_pending_pin(g_arena, 10u, 4u, 0u) == STFS_BLK_OK, "⑤ 未持有区间入表");
    tc_diag_zero(&d);
    (void)stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 6000u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d);
    chk(d.dropped == 1u, "⑤ NOT_HELD ⇒ dropped 1 次");
    chk(d.pinned == 0u, "⑤ NOT_HELD ⇒ 移出表（不留着永远重试）");
    chk(d.freed_clusters == 0u, "⑤ NOT_HELD 不算放掉（不虚报）");

    /* oldest_ms：trim 未完成 ⇒ 条目留着，最老空置时长 = now - 入表时刻 */
    chk(tc_cool_init((uint64_t)TC_SMALL_TOTAL, 1000u, 5000u) == (int)STFS_BLK_OK, "⑤ 表 init");
    chk(stfs_cooling_pending_pin(g_arena, 20u, 4u, 1000u) == STFS_BLK_OK, "⑤ 入表于 t=1000");
    tc_diag_zero(&d);
    (void)stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 7000u, (uint32_t)STFS_COOLING_TRIM_PENDING, 0u, &d);
    chk(d.oldest_ms == 6000u, "⑤ oldest_ms = now - 入表时刻 = 6000");
    chk(d.pinned == 1u, "⑤ trim 未完成 ⇒ 仍钉着");

    /* 入参校验 */
    chk(stfs_cooling_pending_init(g_arena, (uint64_t)TC_ARENA_BYTES, (uint64_t)TC_SMALL_TOTAL,
                                  0u, 5000u) == STFS_BLK_ERR_BADARG, "⑤ bucket_ms = 0 ⇒ BADARG");
    chk(stfs_cooling_pending_init(g_arena, (uint64_t)TC_ARENA_BYTES, (uint64_t)TC_SMALL_TOTAL,
                                  1000u, 0u) == STFS_BLK_ERR_BADARG, "⑤ 冷却期 = 0 ⇒ BADARG");
    chk(stfs_cooling_pending_init(g_arena, 16u, (uint64_t)TC_SMALL_TOTAL,
                                  1000u, 5000u) == STFS_BLK_ERR_NO_SCRATCH, "⑤ arena 太小 ⇒ NO_SCRATCH");
    chk(stfs_cooling_pending_init((void *)((uint8_t *)g_arena + 1u), (uint64_t)TC_ARENA_BYTES,
                                  (uint64_t)TC_SMALL_TOTAL, 1000u, 5000u) == STFS_BLK_ERR_BADARG,
        "⑤ arena 未 8 字节对齐 ⇒ BADARG");
    chk(stfs_cooling_pending_pin(g_arena, 0u, 0u, 0u) == STFS_BLK_ERR_BADARG, "⑤ 0 簇 ⇒ BADARG");
    tc_diag_zero(&d);
    d.struct_size = 8u;   /* 布局不符：不按错的布局写 */
    chk(stfs_cooling_sweep(g_arena, TC_CTX_SMALL, 8000u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d)
        == STFS_BLK_ERR_BADARG, "⑤ struct_size 不符 ⇒ BADARG");
    chk(stfs_cooling_sweep(g_arena, NULL, 8000u, (uint32_t)STFS_COOLING_TRIM_DONE, 0u, &d)
        == STFS_BLK_ERR_BADARG, "⑤ alloc_ctx 为空 ⇒ BADARG");
    printf("WP2.2 ⑤ 失败路径/读数 %s\n", (g_fails == before) ? "PASS" : "FAIL");
}

int stfs_run_cooling_tests(void)
{
    printf("== WP2.2 到期驱动器（cooling sweeper）==\n");
    tc_case_bucket_due();
    tc_case_incremental();
    tc_case_trim();
    tc_case_merge_full();
    tc_case_failures();
    return (int)g_fails;
}

unsigned stfs_cooling_checks(void)
{
    return g_checks;
}