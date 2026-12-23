/*
 * test_refcount.c — E0 原型单测：extent 引用计数表
 *
 * 覆盖：基本 retain/release/reap、双释放与僵尸项（UNDERFLOW/ZERO）、重叠与越界、
 * 容量不足、事务提交/回滚、挂载期 rebuild、以及确定性随机模型与 oracle 对拍。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "../refcount.h"
#include <stdio.h>
#include <string.h>

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_fails++;                                                         \
            printf("  [FAIL] %s:%d  %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                      \
    } while (0)

#define CHECK_RC(expr, want, msg)                                              \
    do {                                                                       \
        refc_status_t rc_ = (expr);                                            \
        g_checks++;                                                            \
        if (rc_ != (want)) {                                                   \
            g_fails++;                                                         \
            printf("  [FAIL] %s:%d  %s (rc=%d want=%d)\n", __FILE__, __LINE__, \
                   (msg), (int)rc_, (int)(want));                              \
        }                                                                      \
    } while (0)

static void test_basic(void)
{
    refc_entry_t mem[16];
    refc_table_t t;
    uint32_t r = 99u;

    printf("-- test_basic --\n");
    CHECK_RC(refc_init(&t, mem, 16u, 1024u), REFC_OK, "init");
    CHECK_RC(refc_retain(&t, 10u, 4u), REFC_OK, "retain 10,4");
    CHECK_RC(refc_query(&t, 10u, 4u, &r), REFC_OK, "query");
    CHECK(r == 1u, "refs 1 after first retain");
    CHECK_RC(refc_retain(&t, 10u, 4u), REFC_OK, "retain again");
    CHECK_RC(refc_query(&t, 10u, 4u, &r), REFC_OK, "query 2");
    CHECK(r == 2u, "refs 2 after second retain");
    CHECK(refc_live_count(&t) == 1u, "live_count 1");
    CHECK(refc_live_clusters(&t) == 4u, "live_clusters 4");
    CHECK_RC(refc_release(&t, 10u, 4u, &r), REFC_OK, "release 1");
    CHECK(r == 1u, "out_refs 1");
    CHECK_RC(refc_release(&t, 10u, 4u, &r), REFC_OK, "release 2");
    CHECK(r == 0u, "out_refs 0");
    CHECK(refc_live_count(&t) == 0u, "live_count 0 (zombie not live)");
    CHECK(refc_live_clusters(&t) == 0u, "live_clusters 0");
    CHECK_RC(refc_query(&t, 10u, 4u, &r), REFC_OK, "query zombie");
    CHECK(r == 0u, "zombie query refs 0");
    CHECK_RC(refc_reap(&t, 10u, 4u), REFC_OK, "reap zeroed");
    CHECK_RC(refc_query(&t, 10u, 4u, &r), REFC_ERR_NOTFOUND, "query after reap");
    CHECK_RC(refc_check(&t), REFC_OK, "check");

    /* 相邻允许、重叠拒、同首不同长拒 */
    CHECK_RC(refc_retain(&t, 10u, 4u), REFC_OK, "retain 10,4");
    CHECK_RC(refc_retain(&t, 14u, 2u), REFC_OK, "adjacent 14,2 allowed");
    CHECK_RC(refc_retain(&t, 12u, 1u), REFC_ERR_OVERLAP, "overlap 12,1 rejected");
    CHECK_RC(refc_retain(&t, 8u, 3u), REFC_ERR_OVERLAP, "overlap 8,3 rejected");
    CHECK_RC(refc_retain(&t, 8u, 2u), REFC_OK, "adjacent 8,2 allowed");
    CHECK_RC(refc_retain(&t, 10u, 5u), REFC_ERR_RANGE, "same first different len");

    /* 越界 / 非法参数 / 饱和 */
    CHECK_RC(refc_retain(&t, 1022u, 4u), REFC_ERR_RANGE, "beyond cluster_capacity");
    CHECK_RC(refc_retain(&t, 1024u, 1u), REFC_ERR_RANGE, "first == capacity rejected");
    CHECK_RC(refc_retain(&t, 1020u, 4u), REFC_OK, "ends exactly at capacity allowed");
    CHECK_RC(refc_retain(&t, 20u, 0u), REFC_ERR_BADARG, "clusters 0 rejected");
    CHECK_RC(refc_retain(&t, UINT64_MAX - 1u, 4u), REFC_ERR_BADARG, "end overflow rejected");
    CHECK_RC(refc_check(&t), REFC_OK, "check after mix");
}

static void test_underflow_and_errors(void)
{
    refc_entry_t mem[4];
    refc_table_t t;
    uint32_t r = 99u;

    printf("-- test_underflow_and_errors --\n");
    CHECK_RC(refc_init(&t, mem, 4u, 0u), REFC_OK, "init");
    CHECK_RC(refc_release(&t, 10u, 4u, &r), REFC_ERR_UNDERFLOW, "release never-retained");
    CHECK(t.n_underflow == 1u, "underflow counted 1");
    CHECK_RC(refc_retain(&t, 10u, 4u), REFC_OK, "retain");
    CHECK_RC(refc_release(&t, 10u, 4u, &r), REFC_OK, "release to zero");
    CHECK_RC(refc_release(&t, 10u, 4u, &r), REFC_ERR_UNDERFLOW, "double release caught");
    CHECK(t.n_underflow == 2u, "underflow counted 2");
    CHECK_RC(refc_retain(&t, 10u, 4u), REFC_ERR_ZERO, "zombie retain rejected");
    CHECK_RC(refc_release(&t, 10u, 5u, &r), REFC_ERR_RANGE, "release clusters mismatch");
    CHECK_RC(refc_reap(&t, 10u, 4u), REFC_OK, "reap");
    CHECK_RC(refc_reap(&t, 10u, 4u), REFC_ERR_NOTFOUND, "reap twice");
    CHECK_RC(refc_retain(&t, 10u, 4u), REFC_OK, "retain after reap");
    CHECK_RC(refc_reap(&t, 10u, 4u), REFC_ERR_RANGE, "reap live rejected");
    CHECK_RC(refc_retain(&t, 10u, 4u), REFC_OK, "retain to 2");
    CHECK_RC(refc_retain(&t, 10u, 4u), REFC_OK, "retain to 3");
    CHECK(t.count == 1u, "single entry");
}

static void test_capacity(void)
{
    refc_entry_t mem[2];
    refc_table_t t;

    printf("-- test_capacity --\n");
    CHECK_RC(refc_init(&t, mem, 2u, 0u), REFC_OK, "init cap 2");
    CHECK_RC(refc_retain(&t, 1u, 1u), REFC_OK, "e1");
    CHECK_RC(refc_retain(&t, 2u, 1u), REFC_OK, "e2");
    CHECK_RC(refc_retain(&t, 3u, 1u), REFC_ERR_NOSPACE, "third extent NOSPACE");
    CHECK_RC(refc_retain(&t, 2u, 1u), REFC_OK, "existing extent still retainable when full");
    CHECK_RC(refc_check(&t), REFC_OK, "check");
    CHECK(refc_init(&t, NULL, 2u, 0u) == REFC_ERR_BADARG, "NULL entries rejected");
    CHECK(refc_init(&t, mem, 0u, 0u) == REFC_ERR_BADARG, "zero capacity rejected");
}

static void dump_query(const refc_table_t *t, uint64_t f, uint32_t c, uint32_t want, const char *label)
{
    uint32_t r = 0u;
    refc_status_t rc = refc_query(t, f, c, &r);

    CHECK_RC(rc, REFC_OK, label);
    CHECK(r == want, label);
}

static void test_txn(void)
{
    refc_entry_t mem[16];
    refc_table_t t;
    refc_txn_t tx;
    uint32_t r = 0u;
    int i;

    printf("-- test_txn --\n");
    CHECK_RC(refc_init(&t, mem, 16u, 0u), REFC_OK, "init");
    CHECK_RC(refc_retain(&t, 10u, 4u), REFC_OK, "a ref1");
    CHECK_RC(refc_retain(&t, 20u, 2u), REFC_OK, "b ref1");
    CHECK_RC(refc_retain(&t, 20u, 2u), REFC_OK, "b ref2");
    CHECK_RC(refc_txn_begin(&tx, &t), REFC_OK, "begin");
    CHECK_RC(refc_txn_begin(&tx, &t), REFC_ERR_TXN, "nested begin rejected");
    CHECK_RC(refc_txn_retain(&tx, 30u, 1u), REFC_OK, "tx retain new c");
    CHECK_RC(refc_txn_release(&tx, 10u, 4u, &r), REFC_OK, "tx release a to 0");
    CHECK(r == 0u, "tx release reports 0 (commit-then-free protocol)");
    CHECK_RC(refc_txn_release(&tx, 20u, 2u, &r), REFC_OK, "tx release b to 1");
    CHECK_RC(refc_txn_rollback(&tx), REFC_OK, "rollback");
    dump_query(&t, 10u, 4u, 1u, "rollback restores a=1");
    dump_query(&t, 20u, 2u, 2u, "rollback restores b=2");
    CHECK_RC(refc_query(&t, 30u, 1u, &r), REFC_ERR_NOTFOUND, "rollback removes c");
    CHECK_RC(refc_check(&t), REFC_OK, "check after rollback");

    CHECK_RC(refc_txn_begin(&tx, &t), REFC_OK, "begin 2");
    CHECK_RC(refc_txn_retain(&tx, 30u, 1u), REFC_OK, "tx retain new c");
    CHECK_RC(refc_txn_release(&tx, 10u, 4u, &r), REFC_OK, "tx release a to 0");
    CHECK_RC(refc_txn_commit(&tx), REFC_OK, "commit");
    dump_query(&t, 10u, 4u, 0u, "commit persists a=0");
    dump_query(&t, 20u, 2u, 2u, "b unchanged");
    dump_query(&t, 30u, 1u, 1u, "c persisted");
    CHECK_RC(refc_reap(&t, 10u, 4u), REFC_OK, "reap a after commit+free");
    CHECK_RC(refc_check(&t), REFC_OK, "check after commit");

    /* undo 容量满：第 65 条被拒，rollback 仍必须把前 64 条全还原 */
    CHECK_RC(refc_txn_begin(&tx, &t), REFC_OK, "begin 3");
    for (i = 0; i < (int)REFC_TXN_MAX_OPS; i++) {
        CHECK_RC(refc_txn_retain(&tx, 20u, 2u), REFC_OK, "tx retain fill");
    }
    CHECK_RC(refc_txn_retain(&tx, 20u, 2u), REFC_ERR_TXN, "65th tx op rejected");
    CHECK_RC(refc_txn_rollback(&tx), REFC_OK, "rollback full log");
    dump_query(&t, 20u, 2u, 2u, "b restored to 2 after full-log rollback");

    CHECK_RC(refc_txn_retain(&tx, 20u, 2u), REFC_ERR_TXN, "op outside txn rejected");
    CHECK_RC(refc_txn_commit(&tx), REFC_ERR_TXN, "commit outside txn rejected");
    CHECK_RC(refc_txn_rollback(&tx), REFC_ERR_TXN, "rollback outside txn rejected");
}

static void test_rebuild(void)
{
    static const refc_edge_t edges[] = {
        { 1u, 10u, 4u },
        { 2u, 10u, 4u },
        { 2u, 20u, 1u },
        { 3u, 20u, 1u },
        { 3u, 30u, 8u },
    };
    refc_entry_t mem[16];
    refc_entry_t mem2[16];
    refc_table_t t;
    refc_table_t t2;
    uint32_t i;

    printf("-- test_rebuild --\n");
    CHECK_RC(refc_init(&t, mem, 16u, 0u), REFC_OK, "init");
    CHECK_RC(refc_rebuild(&t, edges, (uint32_t)(sizeof(edges) / sizeof(edges[0]))), REFC_OK, "rebuild");
    dump_query(&t, 10u, 4u, 2u, "10,4 refs 2");
    dump_query(&t, 20u, 1u, 2u, "20,1 refs 2");
    dump_query(&t, 30u, 8u, 1u, "30,8 refs 1");
    CHECK(refc_live_count(&t) == 3u, "3 live extents");
    CHECK(refc_live_clusters(&t) == 13u, "live clusters 4+1+8=13");
    CHECK_RC(refc_check(&t), REFC_OK, "rebuild check");

    CHECK_RC(refc_init(&t2, mem2, 16u, 0u), REFC_OK, "init 2");
    for (i = 0u; i < (uint32_t)(sizeof(edges) / sizeof(edges[0])); i++) {
        CHECK_RC(refc_retain(&t2, edges[i].first, edges[i].clusters), REFC_OK, "incremental retain");
    }
    CHECK(t.count == t2.count, "rebuild count matches incremental");
    for (i = 0u; i < t.count; i++) {
        CHECK(t.entries[i].first == t2.entries[i].first &&
                  t.entries[i].clusters == t2.entries[i].clusters &&
                  t.entries[i].refs == t2.entries[i].refs,
              "rebuild entry matches incremental");
    }
}

/* 确定性随机模型：32 个互不相交 extent，操作序列与 oracle 对拍。 */
static void test_randomized_oracle(void)
{
    enum { NSLOT = 32, STEPS = 8000 };
    refc_entry_t mem[64];
    refc_table_t t;
    uint64_t first[NSLOT];
    uint32_t size[NSLOT];
    uint32_t refs[NSLOT];
    uint8_t present[NSLOT];
    uint64_t state = UINT64_C(0x9E3779B97F4A7C15);
    uint64_t cursor = 1u;
    int i, step;

    printf("-- test_randomized_oracle --\n");
    memset(refs, 0, sizeof(refs));
    memset(present, 0, sizeof(present));
    for (i = 0; i < NSLOT; i++) {
        state = state * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        size[i] = 1u + (uint32_t)((state >> 33) % 5u);
        first[i] = cursor;
        cursor += size[i];
    }
    CHECK_RC(refc_init(&t, mem, 64u, cursor), REFC_OK, "init");

    for (step = 0; step < STEPS; step++) {
        int slot;
        int op;
        uint32_t exp_live = 0u;
        uint64_t exp_clusters = 0u;
        refc_status_t rc;
        uint32_t out = 0u;

        state = state * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        slot = (int)((state >> 16) % (uint64_t)NSLOT);
        state = state * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        op = (int)((state >> 20) % 100u);

        if (op < 45) {
            /* retain（可能建新、可能拒绝僵尸） */
            if (present[slot] != 0u && refs[slot] == 0u) {
                rc = refc_retain(&t, first[slot], size[slot]);
                CHECK_RC(rc, REFC_ERR_ZERO, "oracle: zombie retain rejected");
            } else {
                rc = refc_retain(&t, first[slot], size[slot]);
                CHECK_RC(rc, REFC_OK, "oracle: retain ok");
                present[slot] = 1u;
                refs[slot] += 1u;
            }
        } else if (op < 80) {
            /* release */
            rc = refc_release(&t, first[slot], size[slot], &out);
            if (present[slot] != 0u && refs[slot] > 0u) {
                refs[slot] -= 1u;
                CHECK_RC(rc, REFC_OK, "oracle: release ok");
                CHECK(out == refs[slot], "oracle: release out_refs matches");
            } else {
                CHECK_RC(rc, REFC_ERR_UNDERFLOW, "oracle: release underflow");
            }
        } else if (op < 92) {
            /* reap 归零项 */
            rc = refc_reap(&t, first[slot], size[slot]);
            if (present[slot] != 0u && refs[slot] == 0u) {
                present[slot] = 0u;
                CHECK_RC(rc, REFC_OK, "oracle: reap zero");
            } else if (present[slot] != 0u) {
                CHECK_RC(rc, REFC_ERR_RANGE, "oracle: reap live rejected");
            } else {
                CHECK_RC(rc, REFC_ERR_NOTFOUND, "oracle: reap absent");
            }
        } else {
            /* query */
            rc = refc_query(&t, first[slot], size[slot], &out);
            if (present[slot] != 0u) {
                CHECK_RC(rc, REFC_OK, "oracle: query present");
                CHECK(out == refs[slot], "oracle: query refs matches");
            } else {
                CHECK_RC(rc, REFC_ERR_NOTFOUND, "oracle: query absent");
            }
        }

        CHECK_RC(refc_check(&t), REFC_OK, "oracle: check invariant");
        for (i = 0; i < NSLOT; i++) {
            if (present[i] != 0u && refs[i] > 0u) {
                exp_live += 1u;
                exp_clusters += (uint64_t)size[i];
            }
        }
        CHECK(refc_live_count(&t) == exp_live, "oracle: live_count matches");
        CHECK(refc_live_clusters(&t) == exp_clusters, "oracle: live_clusters matches");
        if (g_fails > 10) {
            break; /* 早期失败不刷屏 */
        }
    }
    CHECK(t.n_underflow > 0u, "oracle: at least one underflow path exercised");
}

int main(void)
{
    test_basic();
    test_underflow_and_errors();
    test_capacity();
    test_txn();
    test_rebuild();
    test_randomized_oracle();
    printf("[E0] test_refcount: %d checks, %d failed\n", g_checks, g_fails);
    return (g_fails == 0) ? 0 : 1;
}
