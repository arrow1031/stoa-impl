/*
 * test/test_block.c — 包 70 批 70-D 用例（AC-70.10 迁入路径 / AC-70.14 封块判定）
 *
 * 本文件**不再提供 main**：唯一的运行器在 test_reserve_grow.c。
 * 这里只提供入口 stfs_run_block_tests()，跑 70.10 / 70.14 两条用例，
 * 打印对应的 PASS / FAIL 标记，并返回**失败条数**（0 = 全过）。
 *
 * 纪律：无动态分配、无运行期断言；本文件在 test/ 内，允许使用 <stdio.h>。
 */

#include <stdio.h>
#include "../stfs_block_alloc.h"

#define TB_MAX_WRITES     8u
#define TB_BLOCK_CLUSTERS 16u

/* ── 迁移写入钩子：记录每次写调用的源序号与目标簇号，并数整理调用次数 ── */
typedef struct tb_write_ctx {
    uint64_t seq[TB_MAX_WRITES];   /* 第 k 次写调用携带的源序号 */
    uint64_t dst[TB_MAX_WRITES];   /* 第 k 次写调用的目标簇号 */
    uint64_t count;                /* 写调用总数 */
    uint64_t compact_calls;        /* 整理钩子被调用的次数（迁入路径必须为 0） */
} tb_write_ctx_t;

static stfs_blk_status_t tb_write_fn(void *ctx, uint64_t src_index,
                                     uint64_t dst_cluster, uint64_t cluster_count)
{
    tb_write_ctx_t *c = (tb_write_ctx_t *)ctx;
    if (c == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    if (c->count < TB_MAX_WRITES) {
        c->seq[c->count] = src_index;
        c->dst[c->count] = dst_cluster;
    }
    c->count += 1;
    (void)cluster_count;
    return STFS_BLK_OK;
}

static stfs_blk_status_t tb_compact_fn(void *ctx)
{
    tb_write_ctx_t *c = (tb_write_ctx_t *)ctx;
    if (c == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    c->compact_calls += 1;
    return STFS_BLK_OK;
}

static void tb_reset_ctx(tb_write_ctx_t *c, uint64_t n)
{
    uint64_t i;
    for (i = 0; i < TB_MAX_WRITES; i++) {
        c->seq[i] = 0;
        c->dst[i] = 0;
    }
    c->count = 0;
    c->compact_calls = 0;
    (void)n;
}

static void tb_fill_free(stfs_cluster_state_t *states, uint64_t n)
{
    uint64_t i;
    for (i = 0; i < n; i++) {
        states[i] = STFS_CLUSTER_FREE;
    }
}

/* ── AC-70.10：按源顺序写、不调用整理、结果天然紧凑；放不下 ⇒ 报错且不部分生效 ── */
static int test_ac70_10(void)
{
    stfs_cluster_state_t states[TB_BLOCK_CLUSTERS];
    stfs_reclaim_extent_t entries[3];
    stfs_block_migrate_request_t req;
    stfs_block_migrate_result_t res;
    tb_write_ctx_t wc;
    stfs_blk_status_t st;
    uint64_t i;
    uint64_t expect_dst;
    uint64_t permille = 0;
    int ok = 1;

    tb_reset_ctx(&wc, 0);
    tb_fill_free(states, TB_BLOCK_CLUSTERS);

    /* 源条目按源顺序排列，簇数 1 / 2 / 1（合计 4 簇） */
    entries[0].first_cluster = 100; entries[0].cluster_count = 1;
    entries[1].first_cluster = 200; entries[1].cluster_count = 2;
    entries[2].first_cluster = 300; entries[2].cluster_count = 1;

    req.states = states;
    req.block_clusters = TB_BLOCK_CLUSTERS;
    req.start_cluster = 0;
    req.entries = entries;
    req.entry_count = 3;
    req.pad = 0;
    req.write_fn = tb_write_fn;
    req.compact_fn = tb_compact_fn;
    req.write_ctx = &wc;
    req.compact_ctx = &wc;

    res.entries_written = 0;
    res.used_clusters = 0;
    res.gap_clusters = 0;

    st = stfs_block_migrate_in(&req, &res);
    if (st != STFS_BLK_OK) {
        ok = 0;
    }
    if (wc.count != 3 || res.entries_written != 3) {
        ok = 0;
    }
    for (i = 0; i < 3; i++) {
        if (wc.seq[i] != i) {          /* 写调用序列与源顺序逐项相等 */
            ok = 0;
        }
    }
    expect_dst = 0;
    for (i = 0; i < 3; i++) {          /* 目标按源顺序顺序追加 */
        if (wc.dst[i] != expect_dst) {
            ok = 0;
        }
        expect_dst += entries[i].cluster_count;
    }
    if (wc.compact_calls != 0) {       /* 迁入路径一次都不调用整理 */
        ok = 0;
    }
    if (res.used_clusters != 4 || res.gap_clusters != 0) { /* 天然紧凑 */
        ok = 0;
    }

    st = stfs_block_frag_permille(res.used_clusters, res.gap_clusters, &permille);
    if (st != STFS_BLK_OK || permille != 0) {
        ok = 0;
    }

    /* 负对照：目标块容量不足 ⇒ 明确报错且一个条目都不写出 */
    {
        tb_write_ctx_t wc2;
        stfs_block_migrate_request_t req2;
        stfs_block_migrate_result_t res2;

        tb_reset_ctx(&wc2, 0);
        res2.entries_written = 0;
        res2.used_clusters = 0;
        res2.gap_clusters = 0;
        req2 = req;
        req2.block_clusters = 3;       /* 需 4 簇 > 3 ⇒ 放不下 */
        req2.write_ctx = &wc2;
        req2.compact_ctx = &wc2;

        st = stfs_block_migrate_in(&req2, &res2);
        if (st == STFS_BLK_OK) {
            ok = 0;
        }
        if (wc2.count != 0) {
            ok = 0;
        }
    }

    /* 2026-12-30：gap 只数本块 [start_cluster, start_cluster+total) 内的空隙，
     * 不得把块前面的空闲簇算进来（旧实现从 0 起算 ⇒ start_cluster=4 时空隙虚增）。 */
    {
        tb_write_ctx_t wc3;
        stfs_cluster_state_t st3[TB_BLOCK_CLUSTERS];
        stfs_reclaim_extent_t e3[1];
        stfs_block_migrate_request_t req3;
        stfs_block_migrate_result_t res3;

        tb_reset_ctx(&wc3, 0);
        tb_fill_free(st3, TB_BLOCK_CLUSTERS);
        e3[0].first_cluster = 500;
        e3[0].cluster_count = 1;
        req3 = req;
        req3.states = st3;
        req3.start_cluster = 4;
        req3.entries = e3;
        req3.entry_count = 1;
        req3.write_ctx = &wc3;
        req3.compact_ctx = &wc3;
        res3.entries_written = 0;
        res3.used_clusters = 0;
        res3.gap_clusters = 99;
        st = stfs_block_migrate_in(&req3, &res3);
        if (st != STFS_BLK_OK || res3.used_clusters != 1 || res3.gap_clusters != 0) {
            ok = 0;
        }
    }

    printf("AC-70.10 %s (entries=%llu ordered=%llu compact_calls=%llu "
           "used=%llu gap=%llu frag_permille=%llu)\n",
           ok ? "PASS" : "FAIL",
           (unsigned long long)res.entries_written,
           (unsigned long long)wc.count,
           (unsigned long long)wc.compact_calls,
           (unsigned long long)res.used_clusters,
           (unsigned long long)res.gap_clusters,
           (unsigned long long)permille);
    return ok ? 0 : 1;
}

/* ── AC-70.14：封块判定（日志阈值 / 子文件夹严格超限；未达阈值不封块） ── */
static int test_ac70_14(void)
{
    stfs_block_state_t slot;
    stfs_block_seal_request_t req;
    stfs_block_seal_result_t res;
    stfs_blk_status_t st;
    int ok = 1;

    /* 1) 未达阈值（日志低于阈值、子文件夹恰等于上限）：不封块，状态一字不改 */
    slot = STFS_BLOCK_OPEN;
    req.state_slot = &slot;
    req.block_id = 7;
    req.journal_used = 999;
    req.journal_threshold = 1000;
    req.subfolder_count = 5;
    req.subfolder_limit = 5;
    st = stfs_block_seal_check(&req, &res);
    if (st != STFS_BLK_OK) { ok = 0; }
    if (res.sealed != 0) { ok = 0; }
    if (res.reason != STFS_SEAL_NOT_TRIGGERED) { ok = 0; }
    if (slot != STFS_BLOCK_OPEN) { ok = 0; }

    /* 2) 日志达阈值：正常成功封块 */
    slot = STFS_BLOCK_OPEN;
    req.journal_used = 1000;
    st = stfs_block_seal_check(&req, &res);
    if (st != STFS_BLK_OK) { ok = 0; }
    if (res.sealed != 1) { ok = 0; }
    if (res.reason != STFS_SEAL_BY_JOURNAL) { ok = 0; }
    if (slot != STFS_BLOCK_SEALED) { ok = 0; }
    if (res.journal_used != 1000) { ok = 0; }

    /* 3) 子文件夹严格超限触发 */
    slot = STFS_BLOCK_OPEN;
    req.journal_used = 100;
    req.subfolder_count = 6;           /* > 5 */
    st = stfs_block_seal_check(&req, &res);
    if (st != STFS_BLK_OK) { ok = 0; }
    if (res.sealed != 1) { ok = 0; }
    if (res.reason != STFS_SEAL_BY_SUBFOLDERS) { ok = 0; }
    if (slot != STFS_BLOCK_SEALED) { ok = 0; }

    /* 4) 两者同时满足：以日志区为准 */
    slot = STFS_BLOCK_OPEN;
    req.journal_used = 1000;
    st = stfs_block_seal_check(&req, &res);
    if (st != STFS_BLK_OK) { ok = 0; }
    if (res.sealed != 1) { ok = 0; }
    if (res.reason != STFS_SEAL_BY_JOURNAL) { ok = 0; }

    printf("AC-70.14 %s (sealed=%u reason=%u journal_used=%llu subfolders=%u)\n",
           ok ? "PASS" : "FAIL",
           (unsigned)res.sealed,
           (unsigned)res.reason,
           (unsigned long long)res.journal_used,
           (unsigned)res.subfolder_count);
    return ok ? 0 : 1;
}

/* 前向声明：本文件的入口在前、用例在后 ⇒ 必须先声明（C99 不允许隐式声明）。 */
static int test_compact_tail_gap(void);

/* ── 入口：由 test_reserve_grow.c 的唯一 main 调用 ── */
int stfs_run_block_tests(void)
{
    int fails = 0;
    fails += test_ac70_10();
    fails += test_ac70_14();
    fails += test_compact_tail_gap();
    return fails;
}


/* ── 紧凑化判定：尾部长空隙的度量（AC-70.10「块内空隙簇数 == 0」之度量入口）────────── */
static int test_compact_tail_gap(void)
{
    stfs_cluster_state_t states[6];
    stfs_compact_request_t req;
    stfs_compact_result_t res;
    uint32_t i;
    int fails = 0;

    /* 正例：天然紧凑（尾部无空隙） */
    for (i = 0u; i < 6u; i++) {
        states[i] = STFS_CLUSTER_USED;
    }
    req.states = states;
    req.clusters = 6u;
    req.pad = 0u;
    if (stfs_compact_tail_gap(&req, &res) != STFS_BLK_OK) fails++;
    if (res.tail_gap_clusters != 0u) fails++;
    if (res.used_clusters != 6u) fails++;
    if (res.needs_compact != 0u) fails++;

    /* 正例：尾部 2 空隙（FREE 与 DELAYED 都算空隙） */
    states[4] = STFS_CLUSTER_FREE;
    states[5] = STFS_CLUSTER_DELAYED;
    if (stfs_compact_tail_gap(&req, &res) != STFS_BLK_OK) fails++;
    if (res.tail_gap_clusters != 2u) fails++;
    if (res.used_clusters != 4u) fails++;
    if (res.needs_compact != 1u) fails++;

    /* 有牙负对照：零簇数 / 空表 / 空指针 ⇒ BADARG（不得静默算成「天然紧凑」） */
    req.clusters = 0u;
    if (stfs_compact_tail_gap(&req, &res) != STFS_BLK_ERR_BADARG) fails++;
    req.clusters = 6u;
    req.states = NULL;
    if (stfs_compact_tail_gap(&req, &res) != STFS_BLK_ERR_BADARG) fails++;
    req.states = states;
    if (stfs_compact_tail_gap(NULL, &res) != STFS_BLK_ERR_BADARG) fails++;
    if (stfs_compact_tail_gap(&req, NULL) != STFS_BLK_ERR_BADARG) fails++;

    printf("AC-70.10 紧凑化判定（尾部长空隙度量）：%s\n", fails ? "FAIL" : "PASS");
    return fails;
}
