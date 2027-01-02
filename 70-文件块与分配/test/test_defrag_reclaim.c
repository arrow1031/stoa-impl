/* test/test_defrag_reclaim.c — 包 70 批 70-E：AC-70.11 / AC-70.12 / AC-70.13
 *                            包 70 批 70-G：给 AC-70.11 补"偏移实测"的正/负对照
 *
 * 批 70-G 的口径：**实测面** `stfs_defrag_block_wired()` 不自述"偏移已指向新块"，
 * 而是调 `wiring->offset_probe` 实测。本文件因此注入四种探针，覆盖四种真实世界形态：
 *   · 已指向目标（真读出来就是 new_lba）      ⇒ 放行，落顺序 trace，释放旧块；
 *   · 仍指向旧块（真读出来是 old_lba）        ⇒ OFFSET_MISMATCH，一个簇都不放；
 *   · 读不到（真读失败）                      ⇒ NOT_WIRED（等同未接线）；
 *   · 干脆没注入探针                          ⇒ NOT_WIRED，且探针调用次数为 0。
 * 这四条必须**成对**存在：只有"已指向目标"那一条，判据就无法区分"真测了"与"没测"。
 * 另有一条**旧面**用例（raw G）：`stfs_defrag_block()` 仍可跑通，但结果里
 * `offset_self_reported == 1`、`offset_measured == 0` —— 自述与实测在结果面**分得开**。
 *
 * B10 追加（本文件末）：搬动**脚印**的生产面 `stfs_defrag_block_footprinted()` 与
 * 本包的**内存面**。口径是"**先登记脚印、后释放旧块**"，判据是**行为**而不是自述：
 * 注入的落地面被调用那一刻旧块仍是"已用"；再用逐点中断停在两者之间复现一次。
 * 未接线 / 落地面拒绝一律 fail-closed（旧块一个簇都不放），身份拿不到就如实登记为缺口。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "stfs_block_alloc.h"
#include "alloc_internal.h"   /* 包内 SPI：退化的判据/读数与整块蒸发的留痕入口（2026-12-14 下移） */

/* 失败计数：**失败必须影响退出码**（否则测试会「静默通过」——本项目明令禁止）。
 * 统筹补齐：原先 main 无条件 `return 0`，用例打印 FAIL 但退出码仍是 0。 */
static unsigned g_fails = 0u;

#define CHK(f, cond, msg) do { \
    if (!(cond)) { printf("  FAIL %s\n", (msg)); (f) = 1; } \
} while (0)

static void init_states(stfs_cluster_state_t *s, uint64_t n) {
    uint64_t i;
    for (i = 0; i < n; ++i) s[i] = STFS_CLUSTER_USED;
}

static uint64_t count_used(const stfs_cluster_state_t *s, uint64_t n) {
    uint64_t i, k = 0u;
    for (i = 0; i < n; ++i) if (s[i] == STFS_CLUSTER_USED) k++;
    return k;
}

/* ── 测试探针：模拟"宿主用包 50 的公开读接口真读父日志条目"的回报 ────────
 * 真实宿主里这一行是 `stfs_journal_entry_read()` 之后的 `entry.child_cluster`；
 * 本包不 include 50，故测试只复现**回报契约**（实测值 + 是否测到）。
 */
static uint64_t g_probe_calls = 0u;

static stfs_blk_status_t probe_target(void *cookie, uint64_t file_id, uint64_t old_lba,
                                      uint64_t new_lba, uint64_t *out_offset,
                                      uint8_t *out_measured) {
    (void)cookie; (void)file_id; (void)old_lba;
    g_probe_calls++;
    *out_offset = new_lba;      /* 真读出来就是目标 */
    *out_measured = 1u;
    return STFS_BLK_OK;
}

static stfs_blk_status_t probe_stale(void *cookie, uint64_t file_id, uint64_t old_lba,
                                     uint64_t new_lba, uint64_t *out_offset,
                                     uint8_t *out_measured) {
    (void)cookie; (void)file_id; (void)new_lba;
    g_probe_calls++;
    *out_offset = old_lba;      /* 真读出来还是旧块：偏移根本没更新 */
    *out_measured = 1u;
    return STFS_BLK_OK;
}

static stfs_blk_status_t probe_unreadable(void *cookie, uint64_t file_id, uint64_t old_lba,
                                          uint64_t new_lba, uint64_t *out_offset,
                                          uint8_t *out_measured) {
    (void)cookie; (void)file_id; (void)old_lba; (void)new_lba;
    g_probe_calls++;
    *out_offset = 0u;
    *out_measured = 0u;
    return STFS_BLK_ERR_NO_FREE;  /* 任何非 OK 都按"测不到"处理（不猜） */
}

static stfs_blk_status_t probe_blind(void *cookie, uint64_t file_id, uint64_t old_lba,
                                     uint64_t new_lba, uint64_t *out_offset,
                                     uint8_t *out_measured) {
    (void)cookie; (void)file_id; (void)old_lba; (void)new_lba;
    g_probe_calls++;
    *out_offset = new_lba;
    *out_measured = 0u;           /* 返回 OK 但明说"没测到"：同样不得当好 */
    return STFS_BLK_OK;
}

/* 请求：**不再**含探针字段（探针在独立的接线结构里，见 stfs_defrag_wiring_t）。 */
static void mk_defrag(stfs_defrag_request_t *r, stfs_volume_kind_t k,
                      uint64_t old_lba, uint64_t new_lba,
                      stfs_cluster_state_t *st, uint64_t n,
                      uint8_t kernel, uint8_t allow, uint8_t gate, uint8_t stop)
{
    r->kind = k;
    r->file_id = 0;
    r->old_lba = old_lba;
    r->new_lba = new_lba;
    r->old_block_states = st;
    r->old_block_clusters = n;
    r->is_kernel_file = kernel;
    r->allow_kernel_file_move = allow;
    r->enforce_kernel_gate = gate;
    r->stop_after_offset_update = stop;
}

/* 接线：默认挂"已指向目标"探针（与真实宿主里"父日志条目已改成新簇"同形）。 */
static void mk_wiring(stfs_defrag_wiring_t *w, stfs_defrag_offset_probe_fn fn) {
    w->struct_size = (uint32_t)sizeof(stfs_defrag_wiring_t);
    w->reserved0 = 0u;
    w->offset_probe = fn;
    w->offset_probe_cookie = 0;
}

static void mk_reclaim(stfs_reserve_reclaim_request_t *r,
                       uint64_t idle, uint64_t idle_thr,
                       uint64_t usage, uint64_t usage_thr,
                       uint64_t resident, uint64_t want, uint8_t both)
{
    int i;
    r->idle_ms = idle;
    r->idle_threshold_ms = idle_thr;
    r->usage_ratio_permille = usage;
    r->usage_threshold_permille = usage_thr;
    r->resident_clusters = resident;
    r->reclaim_clusters = want;
    r->require_both = both;
    for (i = 0; i < 7; ++i) r->pad[i] = 0;
}

static void test_ac70_11(void) {
    int fail = 0;
    uint8_t ok = 0;
    stfs_cluster_state_t st[4];
    stfs_defrag_request_t r;
    stfs_defrag_wiring_t w;
    stfs_defrag_result_t res;

    /* ── 正片：探针**实测**到偏移已指向 new_lba ⇒ 才落顺序、才释放旧块 ── */
    g_probe_calls = 0u;
    init_states(st, 4);
    mk_defrag(&r, STFS_VOLUME_DATA, 100u, 200u, st, 4u, 0u, 1u, 1u, 0u);
    mk_wiring(&w, probe_target);
    CHK(fail, stfs_defrag_block_wired(&r, &w, &res) == STFS_BLK_OK, "11 call");
    CHK(fail, res.migrated == 1, "11 migrated");
    CHK(fail, res.trace.count == 2, "11 trace count");
    CHK(fail, res.trace.offset_update_seq == 1, "11 offset seq");
    CHK(fail, res.trace.free_old_seq == 2, "11 free seq");
    CHK(fail, res.offset_measured == 1, "11 offset measured (not self-reported)");
    CHK(fail, res.offset_self_reported == 0, "11 wired face must not be self-reported");
    CHK(fail, res.offset_matches_new == 1, "11 measured == new");
    CHK(fail, res.offset_cluster == 200u, "11 measured value carried out");
    CHK(fail, res.offset_probe_calls == 1u, "11 probe really called once");
    CHK(fail, res.offset_probe_failed == 0, "11 probe did not fail");
    CHK(fail, stfs_defrag_trace_order_ok(&res.trace, &ok) == STFS_BLK_OK && ok == 1,
        "11 order ok");
    CHK(fail, stfs_defrag_state_consistent(&res, &ok) == STFS_BLK_OK && ok == 1,
        "11 final consistent");
    CHK(fail, st[0] == STFS_CLUSTER_FREE && st[3] == STFS_CLUSTER_FREE,
        "11 old released to FREE");
    printf("AC-70.11 raw A: probe_calls=%llu offset_cluster=%llu measured=%u matches=%u "
           "self_reported=%u trace.count=%llu seq=(%llu,%llu) released=%u\n",
           (unsigned long long)res.offset_probe_calls,
           (unsigned long long)res.offset_cluster, (unsigned)res.offset_measured,
           (unsigned)res.offset_matches_new, (unsigned)res.offset_self_reported,
           (unsigned long long)res.trace.count,
           (unsigned long long)res.trace.offset_update_seq,
           (unsigned long long)res.trace.free_old_seq, (unsigned)res.old_block_released);

    /* ── 负对照①：**整个接线结构都不给** ⇒ NOT_WIRED，一个簇都不放 ─────── */
    {
        stfs_cluster_state_t st1[4];
        stfs_defrag_request_t r1;
        stfs_defrag_result_t res1;
        stfs_blk_status_t rc1;
        uint64_t used_before, used_after;

        g_probe_calls = 0u;
        init_states(st1, 4);
        mk_defrag(&r1, STFS_VOLUME_DATA, 100u, 200u, st1, 4u, 0u, 1u, 1u, 0u);
        used_before = count_used(st1, 4u);
        rc1 = stfs_defrag_block_wired(&r1, 0, &res1);
        used_after = count_used(st1, 4u);
        CHK(fail, rc1 == STFS_BLK_ERR_NOT_WIRED, "11 null wiring must be NOT_WIRED");
        CHK(fail, res1.offset_probe_calls == 0u, "11 null wiring: zero probe calls");
        CHK(fail, res1.offset_measured == 0, "11 null wiring: nothing measured");
        CHK(fail, res1.offset_self_reported == 0, "11 null wiring: not self-reported either");
        CHK(fail, res1.trace.count == 0, "11 null wiring: no order claimed");
        CHK(fail, res1.old_block_released == 0, "11 null wiring: old block not released");
        CHK(fail, res1.old_block_readable == 1, "11 null wiring: old block still readable");
        CHK(fail, used_before == 4u && used_after == 4u,
            "11 null wiring: old_block_states untouched");
        CHK(fail, stfs_defrag_state_consistent(&res1, &ok) == STFS_BLK_OK && ok == 1,
            "11 null wiring: still self-consistent (no dangling)");
        printf("AC-70.11 raw B: rc=%d probe_calls=%llu measured=%u trace.count=%llu "
               "released=%u used(before,after)=(%llu,%llu)\n",
               (int)rc1, (unsigned long long)res1.offset_probe_calls,
               (unsigned)res1.offset_measured, (unsigned long long)res1.trace.count,
               (unsigned)res1.old_block_released,
               (unsigned long long)used_before, (unsigned long long)used_after);
    }

    /* ── 负对照①-b：接线结构给了，但**探针为空** ⇒ 同样 NOT_WIRED ─────── */
    {
        stfs_cluster_state_t st1b[4];
        stfs_defrag_request_t r1b;
        stfs_defrag_wiring_t w1b;
        stfs_defrag_result_t res1b;
        stfs_blk_status_t rc1b;

        g_probe_calls = 0u;
        init_states(st1b, 4);
        mk_defrag(&r1b, STFS_VOLUME_DATA, 100u, 200u, st1b, 4u, 0u, 1u, 1u, 0u);
        mk_wiring(&w1b, 0);           /* ★ 负对照入口：结构在，探针不在 */
        rc1b = stfs_defrag_block_wired(&r1b, &w1b, &res1b);
        CHK(fail, rc1b == STFS_BLK_ERR_NOT_WIRED, "11 empty probe must be NOT_WIRED");
        CHK(fail, res1b.offset_probe_calls == 0u, "11 empty probe: zero probe calls");
        CHK(fail, res1b.trace.count == 0, "11 empty probe: no order claimed");
        CHK(fail, count_used(st1b, 4u) == 4u, "11 empty probe: states untouched");
        printf("AC-70.11 raw B2: rc=%d probe_calls=%llu measured=%u trace.count=%llu\n",
               (int)rc1b, (unsigned long long)res1b.offset_probe_calls,
               (unsigned)res1b.offset_measured, (unsigned long long)res1b.trace.count);
    }

    /* ── 负对照①-c：接线结构**填错**（struct_size 不符）⇒ BADARG（误用与没接线分开报） ── */
    {
        stfs_cluster_state_t st1c[4];
        stfs_defrag_request_t r1c;
        stfs_defrag_wiring_t w1c;
        stfs_defrag_result_t res1c;
        stfs_blk_status_t rc1c;

        g_probe_calls = 0u;
        init_states(st1c, 4);
        mk_defrag(&r1c, STFS_VOLUME_DATA, 100u, 200u, st1c, 4u, 0u, 1u, 1u, 0u);
        mk_wiring(&w1c, probe_target);
        w1c.struct_size = 0u;         /* ★ 填错：必须是 sizeof(...) */
        rc1c = stfs_defrag_block_wired(&r1c, &w1c, &res1c);
        CHK(fail, rc1c == STFS_BLK_ERR_BADARG, "11 bad struct_size must be BADARG");
        CHK(fail, g_probe_calls == 0u, "11 bad wiring: probe must not be called at all");
        printf("AC-70.11 raw B3: rc=%d probe_calls_total=%llu\n",
               (int)rc1c, (unsigned long long)g_probe_calls);
    }

    /* ── 负对照②：探针**真读出来还是旧块** ⇒ OFFSET_MISMATCH，不放 ────── */
    {
        stfs_cluster_state_t st2[4];
        stfs_defrag_request_t r2;
        stfs_defrag_wiring_t w2;
        stfs_defrag_result_t res2;
        stfs_blk_status_t rc2;

        g_probe_calls = 0u;
        init_states(st2, 4);
        mk_defrag(&r2, STFS_VOLUME_DATA, 100u, 200u, st2, 4u, 0u, 1u, 1u, 0u);
        mk_wiring(&w2, probe_stale);
        rc2 = stfs_defrag_block_wired(&r2, &w2, &res2);
        CHK(fail, rc2 == STFS_BLK_ERR_OFFSET_MISMATCH, "11 stale offset must MISMATCH");
        CHK(fail, res2.offset_measured == 1, "11 stale: it *was* measured");
        CHK(fail, res2.offset_cluster == 100u, "11 stale: measured value is the old block");
        CHK(fail, res2.offset_matches_new == 0, "11 stale: does not match new");
        CHK(fail, res2.offset_points_to_new == 0, "11 stale: must not claim offset moved");
        CHK(fail, res2.trace.count == 0, "11 stale: no order claimed");
        CHK(fail, res2.old_block_released == 0, "11 stale: old block not released");
        CHK(fail, count_used(st2, 4u) == 4u, "11 stale: old_block_states untouched");
        printf("AC-70.11 raw C: rc=%d probe_calls=%llu offset_cluster=%llu measured=%u "
               "matches=%u trace.count=%llu released=%u\n",
               (int)rc2, (unsigned long long)res2.offset_probe_calls,
               (unsigned long long)res2.offset_cluster, (unsigned)res2.offset_measured,
               (unsigned)res2.offset_matches_new, (unsigned long long)res2.trace.count,
               (unsigned)res2.old_block_released);
    }

    /* ── 负对照③：探针**读不到**（真读失败）⇒ 等同未接线，不猜 ─────────── */
    {
        stfs_cluster_state_t st3[4];
        stfs_defrag_request_t r3;
        stfs_defrag_wiring_t w3;
        stfs_defrag_result_t res3;
        stfs_blk_status_t rc3;

        g_probe_calls = 0u;
        init_states(st3, 4);
        mk_defrag(&r3, STFS_VOLUME_DATA, 100u, 200u, st3, 4u, 0u, 1u, 1u, 0u);
        mk_wiring(&w3, probe_unreadable);
        rc3 = stfs_defrag_block_wired(&r3, &w3, &res3);
        CHK(fail, rc3 == STFS_BLK_ERR_NOT_WIRED, "11 unreadable probe must NOT_WIRED");
        CHK(fail, res3.offset_probe_calls == 1u, "11 unreadable: probe did get called");
        CHK(fail, res3.offset_probe_failed == 1, "11 unreadable: failure is visible");
        CHK(fail, res3.offset_measured == 0, "11 unreadable: nothing measured");
        CHK(fail, res3.trace.count == 0, "11 unreadable: no order claimed");
        CHK(fail, count_used(st3, 4u) == 4u, "11 unreadable: old_block_states untouched");
        printf("AC-70.11 raw D: rc=%d probe_calls=%llu probe_failed=%u measured=%u "
               "trace.count=%llu\n",
               (int)rc3, (unsigned long long)res3.offset_probe_calls,
               (unsigned)res3.offset_probe_failed, (unsigned)res3.offset_measured,
               (unsigned long long)res3.trace.count);
    }

    /* ── 负对照④：探针返回 OK 但**明说没测到** ⇒ 同样不得当好 ──────────── */
    {
        stfs_cluster_state_t st4[4];
        stfs_defrag_request_t r4;
        stfs_defrag_wiring_t w4;
        stfs_defrag_result_t res4;
        stfs_blk_status_t rc4;

        g_probe_calls = 0u;
        init_states(st4, 4);
        mk_defrag(&r4, STFS_VOLUME_DATA, 100u, 200u, st4, 4u, 0u, 1u, 1u, 0u);
        mk_wiring(&w4, probe_blind);
        rc4 = stfs_defrag_block_wired(&r4, &w4, &res4);
        CHK(fail, rc4 == STFS_BLK_ERR_NOT_WIRED, "11 blind probe must NOT_WIRED");
        CHK(fail, res4.offset_measured == 0, "11 blind: nothing measured");
        CHK(fail, res4.offset_probe_failed == 1, "11 blind: failure is visible");
        CHK(fail, res4.trace.count == 0, "11 blind: no order claimed");
        printf("AC-70.11 raw E: rc=%d probe_calls=%llu blind_measured=%u probe_failed=%u "
               "trace.count=%llu\n",
               (int)rc4, (unsigned long long)res4.offset_probe_calls,
               (unsigned)res4.offset_measured, (unsigned)res4.offset_probe_failed,
               (unsigned long long)res4.trace.count);
    }

    /* 负对照⑤：顺序颠倒 ⇒ 判据必 0（批 70-E 既有对照，保留） */
    {
        stfs_defrag_trace_t bad;
        uint32_t i;
        for (i = 0; i < STFS_DEFRAG_TRACE_SLOTS; ++i) {
            bad.action[i] = STFS_DEFRAG_ACT_NONE;
            bad.seq[i] = 0;
        }
        bad.action[0] = STFS_DEFRAG_ACT_FREE_OLD;
        bad.seq[0] = 1;
        bad.action[1] = STFS_DEFRAG_ACT_OFFSET_UPDATE;
        bad.seq[1] = 2;
        bad.count = 2;
        bad.offset_update_seq = 2;
        bad.free_old_seq = 1;
        CHK(fail, stfs_defrag_trace_order_ok(&bad, &ok) == STFS_BLK_OK && ok == 0,
            "11 reversed order must fail");
    }

    /* 逐点中断：偏移已更新（实测）、旧块未释放 ⇒ 自洽 */
    {
        stfs_cluster_state_t st5[4];
        stfs_defrag_request_t r5;
        stfs_defrag_wiring_t w5;
        stfs_defrag_result_t res5;
        init_states(st5, 4);
        mk_defrag(&r5, STFS_VOLUME_DATA, 300u, 400u, st5, 4u, 0u, 1u, 1u, 1u);
        mk_wiring(&w5, probe_target);
        CHK(fail, stfs_defrag_block_wired(&r5, &w5, &res5) == STFS_BLK_OK, "11 interrupt call");
        CHK(fail, res5.interrupted == 1, "11 interrupted");
        CHK(fail, res5.old_block_released == 0 && res5.old_block_readable == 1,
            "11 old not released, still readable");
        CHK(fail, res5.offset_points_to_new == 1, "11 offset points new");
        CHK(fail, res5.offset_measured == 1 && res5.offset_cluster == 400u,
            "11 interrupt: offset came from measurement");
        CHK(fail, stfs_defrag_state_consistent(&res5, &ok) == STFS_BLK_OK && ok == 1,
            "11 interrupt self-consistent");
        CHK(fail, st5[0] == STFS_CLUSTER_USED, "11 old untouched");
        printf("AC-70.11 raw F: interrupted=%u measured=%u offset_cluster=%llu "
               "released=%u readable=%u\n",
               (unsigned)res5.interrupted, (unsigned)res5.offset_measured,
               (unsigned long long)res5.offset_cluster,
               (unsigned)res5.old_block_released, (unsigned)res5.old_block_readable);
    }

    /* ── 旧面（策略面）：**不实测**，但必须把"这是自述"写在结果里（raw G） ──
     * 这一条是"自述 / 实测分得开"的正面证据：同一个请求、同一个目标，
     * 旧面给出 migrated=1 且 offset_self_reported=1、offset_measured=0、探针 0 次调用。 */
    {
        stfs_cluster_state_t st6[4];
        stfs_defrag_request_t r6;
        stfs_defrag_result_t res6;

        g_probe_calls = 0u;
        init_states(st6, 4);
        mk_defrag(&r6, STFS_VOLUME_DATA, 100u, 200u, st6, 4u, 0u, 1u, 1u, 0u);
        CHK(fail, stfs_defrag_block(&r6, &res6) == STFS_BLK_OK, "11 legacy call");
        CHK(fail, res6.migrated == 1, "11 legacy migrated (70-E behaviour kept)");
        CHK(fail, res6.offset_self_reported == 1, "11 legacy must be marked self-reported");
        CHK(fail, res6.offset_measured == 0, "11 legacy measured nothing");
        CHK(fail, res6.offset_probe_calls == 0u, "11 legacy never calls a probe");
        printf("AC-70.11 raw G: rc=0 migrated=%u self_reported=%u measured=%u "
               "probe_calls=%llu trace.count=%llu\n",
               (unsigned)res6.migrated, (unsigned)res6.offset_self_reported,
               (unsigned)res6.offset_measured, (unsigned long long)res6.offset_probe_calls,
               (unsigned long long)res6.trace.count);
    }

    if (!fail) printf("AC-70.11 PASS (offset_update_seq=1, free_old_seq=2, interrupt=consistent, "
                      "offset measured 4-way + self-report labelled)\n");
    else       g_fails++, printf("AC-70.11 FAIL\n");
}

static void test_ac70_12(void) {
    int fail = 0;
    stfs_cluster_state_t st[2];
    stfs_defrag_request_t r;
    stfs_defrag_wiring_t w;
    stfs_defrag_result_t res;

    /* ① 可引导卷 + allow=1 + 内核文件 ⇒ 仍不迁移（闸门在探针之前，不需要偏移） */
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_BOOTABLE, 1000u, 2000u, st, 2u, 1u, 1u, 1u, 0u);
    mk_wiring(&w, probe_target);
    CHK(fail, stfs_defrag_block_wired(&r, &w, &res) == STFS_BLK_OK, "12 bootable call");
    CHK(fail, res.kind == STFS_VOLUME_BOOTABLE, "12 kind bootable");
    CHK(fail, res.kernel_file == 1, "12 kernel flag");
    CHK(fail, res.migrated == 0, "12 bootable kernel not migrated");
    CHK(fail, res.old_lba == 1000u && res.new_lba == 1000u, "12 LBA unchanged");
    CHK(fail, res.offset_probe_calls == 0u, "12 gate path must not need a probe");
    CHK(fail, res.offset_self_reported == 0, "12 gate path makes no offset claim at all");

    /* ② 数据盘 + allow=1 + 内核文件 ⇒ 允许迁移（探针报"偏移已在 2000"） */
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 1000u, 2000u, st, 2u, 1u, 1u, 1u, 0u);
    mk_wiring(&w, probe_target);
    CHK(fail, stfs_defrag_block_wired(&r, &w, &res) == STFS_BLK_OK, "12 data call");
    CHK(fail, res.kind == STFS_VOLUME_DATA, "12 kind data");
    CHK(fail, res.migrated == 1, "12 data kernel migrated");
    CHK(fail, res.old_lba == 1000u && res.new_lba == 2000u, "12 LBA moved");

    /* ③ 负对照：可引导卷闸门关闭 ⇒ 内核文件会被迁移 */
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_BOOTABLE, 1000u, 2000u, st, 2u, 1u, 1u, 0u, 0u);
    mk_wiring(&w, probe_target);
    CHK(fail, stfs_defrag_block_wired(&r, &w, &res) == STFS_BLK_OK, "12 gate-off call");
    CHK(fail, res.migrated == 1, "12 gate-off migrates (negative control)");

    /* ④ 负对照（批 70-G）：同一个"允许迁移"场景，**拔掉探针** ⇒ 不迁移、不放旧块。
     * 这一条把"闸门"与"接线"两件事分开：AC-70.12 只管闸门，接线缺失由 70-G 管。 */
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 1000u, 2000u, st, 2u, 1u, 1u, 1u, 0u);
    mk_wiring(&w, 0);
    CHK(fail, stfs_defrag_block_wired(&r, &w, &res) == STFS_BLK_ERR_NOT_WIRED,
        "12 no-probe must NOT_WIRED even when migration is allowed");
    CHK(fail, res.migrated == 0 && res.old_block_released == 0,
        "12 no-probe: nothing migrated, nothing released");
    CHK(fail, st[0] == STFS_CLUSTER_USED && st[1] == STFS_CLUSTER_USED,
        "12 no-probe: old_block_states untouched");

    /* ⑤ 旧面仍按 70-E 语义工作（包 90 / B0 的既存调用方就走这条），
     * 但结果必须**自带标签**说明偏移是自述的，不让人误当实测。 */
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 1000u, 2000u, st, 2u, 1u, 1u, 1u, 0u);
    CHK(fail, stfs_defrag_block(&r, &res) == STFS_BLK_OK, "12 legacy call");
    CHK(fail, res.migrated == 1 && res.offset_points_to_new == 1,
        "12 legacy keeps 70-E semantics (no cross-package breakage)");
    CHK(fail, res.offset_self_reported == 1 && res.offset_measured == 0,
        "12 legacy is explicitly labelled self-reported");

    if (!fail) printf("AC-70.12 PASS (bootable LBA=1000 unchanged, data LBA=2000 moved, "
                      "gate-off moves, no-probe fail-closed, legacy labelled self-reported)\n");
    else       g_fails++, printf("AC-70.12 FAIL\n");
}

static void test_ac70_13(void) {
    int fail = 0;
    stfs_reserve_reclaim_request_t r;
    stfs_reserve_reclaim_result_t res;

    /* ① 只满足时间 ⇒ 不回收 */
    mk_reclaim(&r, 10000u, 5000u, 500u, 300u, 100u, 50u, 1u);
    CHK(fail, stfs_reserve_reclaim_eval(&r, &res) == STFS_BLK_OK, "13 time-only call");
    CHK(fail, res.time_ok == 1 && res.usage_ok == 0, "13 time-only flags");
    CHK(fail, res.reclaimed == 0 && res.reclaimed_clusters == 0, "13 time-only no reclaim");
    CHK(fail, res.reason == STFS_RESERVE_RECLAIM_TIME_ONLY, "13 reason time-only");

    /* ② 只满足使用率 ⇒ 不回收 */
    mk_reclaim(&r, 100u, 5000u, 100u, 300u, 100u, 50u, 1u);
    CHK(fail, stfs_reserve_reclaim_eval(&r, &res) == STFS_BLK_OK, "13 usage-only call");
    CHK(fail, res.time_ok == 0 && res.usage_ok == 1, "13 usage-only flags");
    CHK(fail, res.reclaimed == 0 && res.reclaimed_clusters == 0, "13 usage-only no reclaim");
    CHK(fail, res.reason == STFS_RESERVE_RECLAIM_USAGE_ONLY, "13 reason usage-only");

    /* ③ 两条件同时满足 ⇒ 回收 */
    mk_reclaim(&r, 10000u, 5000u, 100u, 300u, 100u, 50u, 1u);
    CHK(fail, stfs_reserve_reclaim_eval(&r, &res) == STFS_BLK_OK, "13 both call");
    CHK(fail, res.time_ok == 1 && res.usage_ok == 1, "13 both flags");
    CHK(fail, res.reclaimed == 1 && res.reclaimed_clusters == 50u, "13 both reclaim");
    CHK(fail, res.reason == STFS_RESERVE_RECLAIM_BOTH, "13 reason both");

    /* ④ 负对照：改成"或"关系 ⇒ 只满足时间也会回收 */
    mk_reclaim(&r, 10000u, 5000u, 500u, 300u, 100u, 50u, 0u);
    CHK(fail, stfs_reserve_reclaim_eval(&r, &res) == STFS_BLK_OK, "13 or-mode call");
    CHK(fail, res.reclaimed == 1, "13 or-mode keeps reclaim (negative control)");

    if (!fail) printf("AC-70.13 PASS (idle=10000/5000 usage=100/300 permille, AND of two conditions)\n");
    else       g_fails++, printf("AC-70.13 FAIL\n");
}

/* ══════════════════════════════════════════════════════════════════════
 * B10 · 搬动脚印（② 的 70 侧**生产面** ＋ 本包**内存面**）
 *
 * 口径：整理**不是**覆盖者，它是脚印的**生产者**——真正的覆盖者是"后来的一次写
 * 又用上了已经释放的簇"。所以每搬一次都要留下 `{旧块, 新块, 序号}` 这条链。
 * 下面这组用例钉住四件事，缺一条就不足以称"能力"：
 *   · **登记先于释放**：判据是**行为**——注入的落地面被调用那一刻，旧块两个簇
 *     都还是"已用"；再用逐点中断停在"脚印已登记、旧块未释放"复现一次；
 *   · **未接线就是红**：没落地面 ⇒ `NOT_WIRED`，连"本来就不迁移"的内核闸门路径
 *     也不许返回绿（这一面不接受"反正没搬"当免罪符）；
 *   · **落地面拒绝 ⇒ 原样透传 ＋ 一个簇都不放**：内存面与日志面同进同退
 *     （内存面不许记得比日志更多），否则恢复侧会看到日志里没有的脚印＝假凭据；
 *   · **身份如实报**：`file_id == 0` 是"本层拿不到"这个**缺口**，登记在案
 *     （`footprint_identity_reported == 0`），绝不替调用方编一个身份。
 * 另有两组负对照：旧的两个入口**一个字节都没变**（`FREE_OLD` 仍是 seq 2、
 * 不碰落地面也不写内存面），以及越界查询报"没有"而不是返回空条目。
 * ══════════════════════════════════════════════════════════════════════ */
#define B10_FP_SLOTS 20u
#define B10_TAG_OLD_LBA 1u
#define B10_TAG_NEW_LBA 2u
#define B10_TAG_SEQ     3u

/* 宿主侧"把这条脚印接到包 50 的载荷链接条目上"的最小长相：`{value, tag}` 三值一条链。
 * 与包 50 的 `stfs_journal_payload_link_t` **同形**（本包不 include 50，故这里只复现
 * 回报契约）：**标签词汇属于归属层**（此处即宿主 / 集成层），包 50 只认 slot 与结构。 */
typedef struct b10_link { uint64_t value; uint32_t tag; uint32_t pad; } b10_link_t;

static stfs_defrag_footprint_t g_sink_fp[B10_FP_SLOTS];
static b10_link_t g_sink_link[B10_FP_SLOTS][3];
static uint64_t g_sink_used_at[B10_FP_SLOTS];   /* sink 被调那一刻旧块还剩几个"已用"簇 */
static uint64_t g_sink_calls = 0u;
static uint64_t g_sink_null_fp = 0u;            /* 落地面拿到空指针 = 契约被破坏 */
static stfs_blk_status_t g_sink_mode = STFS_BLK_OK; /* 想让落地面拒绝时换成别的码 */
static uint64_t g_sink_fail_at_call = 0u;        /* 0 = 从不；k = 第 k 次调用返回 SINK（整批蒸发用） */
static stfs_cluster_state_t *g_b10_states = 0;  /* 只为了"登记时占用表还没被改"这条判据 */
static uint64_t g_b10_n = 0u;

/* B10 的检查条数由本文件自己数（运行器的 `checks=` 不得漏报，同 70-F 口径）。 */
static unsigned g_b10_checks = 0u;
unsigned stfs_b10_footprint_checks(void) { return g_b10_checks; }

#define B10CHK(f, cond, msg) do { g_b10_checks++; CHK(f, cond, msg); } while (0)

static void b10_state_seen(stfs_cluster_state_t *st, uint64_t n) {
    g_b10_states = st;
    g_b10_n = n;
}

/* 落地面：先把"这一刻旧块还剩几个已用簇"记下来 —— 这就是"登记先于释放"的**行为**证据；
 * 再把 `{旧块, 新块, 序号}` 按宿主的方式摆成三条带标签的链接（本包不解释这些标签）。 */
static stfs_blk_status_t b10_sink(void *cookie, const stfs_defrag_footprint_t *fp) {
    uint64_t i = g_sink_calls;
    (void)cookie;
    if (fp == 0) {
        g_sink_null_fp = 1u;
        return STFS_BLK_ERR_SINK;
    }
    if (i < (uint64_t)B10_FP_SLOTS) {
        g_sink_fp[i] = *fp;
        g_sink_used_at[i] = count_used(g_b10_states, g_b10_n);
        g_sink_link[i][0].value = fp->old_lba; g_sink_link[i][0].tag = B10_TAG_OLD_LBA;
        g_sink_link[i][1].value = fp->new_lba; g_sink_link[i][1].tag = B10_TAG_NEW_LBA;
        g_sink_link[i][2].value = fp->seq;     g_sink_link[i][2].tag = B10_TAG_SEQ;
        g_sink_link[i][0].pad = 0u;
        g_sink_link[i][1].pad = 0u;
        g_sink_link[i][2].pad = 0u;
    }
    g_sink_calls++;
    if ((g_sink_fail_at_call != 0u) && (g_sink_calls == g_sink_fail_at_call)) {
        return STFS_BLK_ERR_SINK;   /* 只让**第 k 条**落地面失败：验整批回滚 */
    }
    return g_sink_mode;
}

static void b10_reset(void) {
    uint64_t i, j;
    for (i = 0u; i < (uint64_t)B10_FP_SLOTS; ++i) {
        g_sink_fp[i].seq = 0u;
        g_sink_fp[i].old_lba = 0u;
        g_sink_fp[i].new_lba = 0u;
        g_sink_fp[i].file_id = 0u;
        g_sink_fp[i].kind = 0u;
        g_sink_fp[i].clusters = 0u;
        g_sink_used_at[i] = 0u;
        for (j = 0u; j < 3u; ++j) {
            g_sink_link[i][j].value = 0u;
            g_sink_link[i][j].tag = 0u;
            g_sink_link[i][j].pad = 0u;
        }
    }
    g_sink_calls = 0u;
    g_sink_null_fp = 0u;
    g_sink_mode = STFS_BLK_OK;
    g_sink_fail_at_call = 0u;
    g_b10_states = 0;
    g_b10_n = 0u;
    stfs_defrag_footprint_reset();
}

static void mk_fp_wiring(stfs_defrag_footprint_wiring_t *fw,
                         stfs_defrag_footprint_sink_fn fn) {
    fw->struct_size = (uint32_t)sizeof(stfs_defrag_footprint_wiring_t);
    fw->reserved0 = 0u;
    fw->sink = fn;
    fw->sink_cookie = 0;
}

static void test_b10_footprint(void) {
    int fail = 0;
    stfs_cluster_state_t st[4];
    stfs_defrag_request_t r;
    stfs_defrag_wiring_t w;
    stfs_defrag_footprint_wiring_t fw;
    stfs_defrag_result_t res;
    stfs_defrag_footprint_t got, got2;
    uint64_t n = 0u, tot = 0u;

    /* ── 锚点：结构宽度与追加的枚举值（跨包**只读兼容**的前提） ───────── */
    B10CHK(fail, (uint64_t)sizeof(stfs_defrag_footprint_t) == 40u,
           "B10 footprint struct is 40 bytes (no implicit padding)");
    B10CHK(fail, (uint64_t)sizeof(b10_link_t) == 16u,
           "B10 link mirrors the journal payload link (16)");
    B10CHK(fail, (int)STFS_DEFRAG_ACT_FOOTPRINT == 3,
           "B10 trace action appended at 3 (old values untouched)");
    B10CHK(fail, (int)STFS_BLK_ERR_NO_FOOTPRINT == 17,
           "B10 error code appended at 17 (old values untouched)");
    B10CHK(fail, (uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS == 16u,
           "B10 memory face has 16 slots");

    /* ── ① 正常生产路径：登记先于释放（行为证据） ───────────────────── */
    b10_reset();
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 100u, 200u, st, 2u, 0u, 1u, 1u, 0u);
    r.file_id = 7u;
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    b10_state_seen(st, 2u);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_OK,
           "B10 footprinted call is OK");
    B10CHK(fail, res.footprint_registered == 1u,
           "B10 footprint was registered");
    B10CHK(fail, res.footprint_unwired == 0u && res.footprint_failed == 0u,
           "B10 neither unwired nor refused");
    B10CHK(fail, res.footprint_seq == 1u, "B10 first footprint seq is 1");
    B10CHK(fail, res.footprint_old_lba == 100u && res.footprint_new_lba == 200u,
           "B10 chain carries old->new");
    B10CHK(fail, res.footprint_file_id == 7u && res.footprint_identity_reported == 1u,
           "B10 identity reported when the caller gave one");
    B10CHK(fail, res.footprint_sink_calls == 1u && g_sink_calls == 1u &&
           g_sink_null_fp == 0u, "B10 sink called exactly once with a real struct");
    B10CHK(fail, g_sink_fp[0].seq == 1u && g_sink_fp[0].old_lba == 100u &&
           g_sink_fp[0].new_lba == 200u, "B10 sink payload matches the result");
    B10CHK(fail, g_sink_fp[0].kind == (uint32_t)STFS_VOLUME_DATA &&
           g_sink_fp[0].clusters == 2u, "B10 kind/clusters carried verbatim");
    B10CHK(fail, g_sink_used_at[0] == 2u,
           "B10 at registration time the old block was still USED (order is behaviour)");
    B10CHK(fail, res.old_block_released == 1u && count_used(st, 2u) == 0u,
           "B10 after registration the old block was released");
    B10CHK(fail, res.trace.count == 3u, "B10 trace records three actions");
    B10CHK(fail, res.trace.action[0] == STFS_DEFRAG_ACT_OFFSET_UPDATE && res.trace.seq[0] == 1u,
           "B10 trace#0 = OFFSET_UPDATE(1)");
    B10CHK(fail, res.trace.action[1] == STFS_DEFRAG_ACT_FOOTPRINT && res.trace.seq[1] == 2u,
           "B10 trace#1 = FOOTPRINT(2)");
    B10CHK(fail, res.trace.action[2] == STFS_DEFRAG_ACT_FREE_OLD && res.trace.seq[2] == 3u,
           "B10 trace#2 = FREE_OLD(3)");
    B10CHK(fail, res.trace.footprint_seq == 2u && res.trace.free_old_seq == 3u,
           "B10 read order straight off the trace: 1 < 2 < 3");
    {
        uint8_t order_ok = 0u;
        B10CHK(fail, stfs_defrag_trace_order_ok(&res.trace, &order_ok) == STFS_BLK_OK &&
               order_ok == 1u, "B10 trace_order_ok still holds");
    }
    B10CHK(fail, g_sink_link[0][0].value == 100u && g_sink_link[0][0].tag == B10_TAG_OLD_LBA,
           "B10 host-side link[0] = old_lba");
    B10CHK(fail, g_sink_link[0][1].value == 200u && g_sink_link[0][1].tag == B10_TAG_NEW_LBA,
           "B10 host-side link[1] = new_lba");
    B10CHK(fail, g_sink_link[0][2].value == 1u && g_sink_link[0][2].tag == B10_TAG_SEQ,
           "B10 host-side link[2] = seq");
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 1u,
           "B10 memory face holds one entry");
    B10CHK(fail, stfs_defrag_footprint_total(&tot) == STFS_BLK_OK && tot == 1u,
           "B10 memory total is one");
    B10CHK(fail, stfs_defrag_footprint_at(0u, &got) == STFS_BLK_OK && got.seq == 1u &&
           got.old_lba == 100u && got.new_lba == 200u && got.file_id == 7u &&
           got.clusters == 2u, "B10 memory face entry is the same footprint");
    B10CHK(fail, stfs_defrag_footprint_at(1u, &got) == STFS_BLK_ERR_NO_FOOTPRINT,
           "B10 out-of-range index reports NO_FOOTPRINT (no empty-entry hit)");
    B10CHK(fail, stfs_defrag_footprint_latest_for(7u, &got2) == STFS_BLK_OK && got2.seq == 1u,
           "B10 latest_for(known file) finds it");
    B10CHK(fail, stfs_defrag_footprint_latest_for(8u, &got2) == STFS_BLK_ERR_NO_FOOTPRINT,
           "B10 latest_for(unknown file) is NO_FOOTPRINT");
    B10CHK(fail, stfs_defrag_footprint_latest_for(0u, &got2) == STFS_BLK_ERR_BADARG,
           "B10 latest_for(0) is BADARG: unknown identity cannot be queried by identity");
    B10CHK(fail, stfs_defrag_footprint_at(0u, 0) == STFS_BLK_ERR_BADARG &&
           stfs_defrag_footprint_count(0) == STFS_BLK_ERR_BADARG &&
           stfs_defrag_footprint_total(0) == STFS_BLK_ERR_BADARG &&
           stfs_defrag_footprint_latest_for(7u, 0) == STFS_BLK_ERR_BADARG,
           "B10 every memory-face query rejects a null out pointer");

    /* ── ② **注入中断**：停在"脚印已登记、旧块未释放" ───────────────── */
    b10_reset();
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 300u, 400u, st, 2u, 0u, 1u, 1u, 1u); /* stop=1 */
    r.file_id = 9u;
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    b10_state_seen(st, 2u);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_OK,
           "B10 interrupted call is OK");
    B10CHK(fail, res.interrupted == 1u, "B10 interrupted flag set");
    B10CHK(fail, res.footprint_registered == 1u && res.footprint_seq == 1u,
           "B10 footprint registered before the interrupt point");
    B10CHK(fail, res.old_block_released == 0u && res.old_block_readable == 1u,
           "B10 old block NOT released at the interrupt point");
    B10CHK(fail, count_used(st, 2u) == 2u, "B10 interrupt left the states untouched");
    B10CHK(fail, res.trace.count == 2u && res.trace.action[1] == STFS_DEFRAG_ACT_FOOTPRINT &&
           res.trace.seq[1] == 2u && res.trace.footprint_seq == 2u &&
           res.trace.free_old_seq == 0u,
           "B10 interrupt stops right after the footprint (FREE_OLD never happened)");
    B10CHK(fail, g_sink_calls == 1u && g_sink_used_at[0] == 2u,
           "B10 interrupt: the sink saw USED states too");
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 1u,
           "B10 interrupt: the footprint is still in the memory face");

    /* ── ③ 未接线就是红（连"本来就不迁移"的闸门路径也一样） ─────────── */
    b10_reset();
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 500u, 600u, st, 2u, 0u, 1u, 1u, 0u);
    mk_wiring(&w, probe_target);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, 0, &res) == STFS_BLK_ERR_NOT_WIRED,
           "B10 null footprint wiring is NOT_WIRED");
    B10CHK(fail, res.footprint_unwired == 1u && res.footprint_registered == 0u,
           "B10 unwired is flagged, nothing claimed");
    B10CHK(fail, res.migrated == 0u && res.old_block_released == 0u && count_used(st, 2u) == 2u,
           "B10 unwired: nothing moved, nothing released");
    mk_fp_wiring(&fw, 0);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_ERR_NOT_WIRED,
           "B10 struct present but no sink is still NOT_WIRED");
    B10CHK(fail, res.footprint_unwired == 1u && res.footprint_sink_calls == 0u,
           "B10 missing sink: no calls, flagged unwired");
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_BOOTABLE, 700u, 800u, st, 2u, 1u, 1u, 1u, 0u);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, 0, &res) == STFS_BLK_ERR_NOT_WIRED,
           "B10 unwired is red even on the no-migration kernel gate path");
    B10CHK(fail, res.footprint_unwired == 1u,
           "B10 gate-path unwired is flagged (no free pass for doing nothing)");

    /* 填错 ≠ 没接线：结构自述不对 ⇒ BADARG，且 **out 一个字节都没被写** */
    {
        uint64_t k;
        uint8_t touched = 0u;
        unsigned char *p = (unsigned char *)&res;
        init_states(st, 2);
        mk_defrag(&r, STFS_VOLUME_DATA, 900u, 1000u, st, 2u, 0u, 1u, 1u, 0u);
        mk_wiring(&w, probe_target);
        mk_fp_wiring(&fw, b10_sink);
        for (k = 0u; k < (uint64_t)sizeof(res); ++k) p[k] = 0xABu;
        fw.struct_size = 0u;
        B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_ERR_BADARG,
               "B10 bad struct_size is BADARG (not NOT_WIRED)");
        for (k = 0u; k < (uint64_t)sizeof(res); ++k) if (p[k] != 0xABu) touched = 1u;
        B10CHK(fail, touched == 0u, "B10 BADARG leaves out untouched (not one byte)");
        mk_fp_wiring(&fw, b10_sink);
        fw.reserved0 = 1u;
        B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_ERR_BADARG,
               "B10 nonzero reserved0 is BADARG");
        mk_fp_wiring(&fw, b10_sink);
        w.struct_size = 0u;
        B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_ERR_BADARG,
               "B10 bad probe wiring is BADARG on the footprint face too");
        mk_wiring(&w, probe_target);
        B10CHK(fail, g_sink_calls == 0u, "B10 the sink is never reached on BADARG");
    }

    /* ── ④ 落地面拒绝 ⇒ 原样透传 ＋ 旧块一个簇都不放 ───────────────── */
    b10_reset();
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 1100u, 1200u, st, 2u, 0u, 1u, 1u, 0u);
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    g_sink_mode = STFS_BLK_ERR_SINK;
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_ERR_SINK,
           "B10 sink refusal code passes through verbatim");
    B10CHK(fail, res.footprint_failed == 1u && res.footprint_registered == 0u &&
           res.footprint_sink_calls == 1u, "B10 sink refusal is flagged");
    B10CHK(fail, res.old_block_released == 0u && count_used(st, 2u) == 2u,
           "B10 sink refusal: old block NOT released (fail-closed)");
    B10CHK(fail, res.trace.count == 1u && res.trace.footprint_seq == 0u &&
           res.trace.free_old_seq == 0u,
           "B10 sink refusal: neither footprint nor free entered the trace");
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 0u &&
           stfs_defrag_footprint_total(&tot) == STFS_BLK_OK && tot == 0u,
           "B10 sink refusal: memory face remembers nothing (never outlives the log)");
    g_sink_mode = STFS_BLK_ERR_NOT_RELEASABLE;
    init_states(st, 2);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_ERR_NOT_RELEASABLE,
           "B10 a second refusal code is passed through too (never rewritten)");
    g_sink_mode = STFS_BLK_OK;

    /* ── ⑤ 没搬就不许留脚印（测不到 / 测到不符 ⇒ sink 一次都不调） ──── */
    b10_reset();
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 1300u, 1400u, st, 2u, 0u, 1u, 1u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    mk_wiring(&w, probe_unreadable);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_ERR_NOT_WIRED,
           "B10 unreadable probe is NOT_WIRED");
    B10CHK(fail, res.footprint_sink_calls == 0u && g_sink_calls == 0u &&
           res.footprint_registered == 0u,
           "B10 unreadable probe invents no footprint");
    B10CHK(fail, res.footprint_unwired == 0u && res.offset_probe_failed == 1u,
           "B10 probe-missing and probe-blind are kept apart");
    init_states(st, 2);
    mk_wiring(&w, probe_stale);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_ERR_OFFSET_MISMATCH,
           "B10 stale offset is OFFSET_MISMATCH");
    B10CHK(fail, g_sink_calls == 0u && count_used(st, 2u) == 2u,
           "B10 stale offset: no footprint, nothing released");

    /* ── ⑥ 内存面环满：序号单调、累计可见、覆盖后确实查不到 ─────────── */
    b10_reset();
    {
        uint64_t k;
        init_states(st, 1);
        mk_wiring(&w, probe_target);
        mk_fp_wiring(&fw, b10_sink);
        for (k = 0u; k < (uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS + 2u; ++k) {
            st[0] = STFS_CLUSTER_USED;
            mk_defrag(&r, STFS_VOLUME_DATA, 2000u + k, 3000u + k, st, 1u, 0u, 1u, 1u, 0u);
            r.file_id = 100u + k;
            b10_state_seen(st, 1u);
            if (stfs_defrag_block_footprinted(&r, &w, &fw, &res) != STFS_BLK_OK) {
                B10CHK(fail, 0, "B10 ring fill call must be OK");
                break;
            }
        }
        B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK &&
               n == (uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS,
               "B10 memory face caps at SLOTS entries");
        B10CHK(fail, stfs_defrag_footprint_total(&tot) == STFS_BLK_OK &&
               tot == (uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS + 2u,
               "B10 total still reports the full history count");
        B10CHK(fail, g_sink_calls == (uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS + 2u,
               "B10 memory face and log face advanced together (same count)");
        B10CHK(fail, stfs_defrag_footprint_at(0u, &got) == STFS_BLK_OK && got.seq == 3u &&
               got.file_id == 102u,
               "B10 oldest retained entry is the 3rd footprint");
        B10CHK(fail, stfs_defrag_footprint_at((uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS - 1u, &got)
               == STFS_BLK_OK && got.seq == (uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS + 2u,
               "B10 newest entry is the last one (seq monotone)");
        B10CHK(fail, stfs_defrag_footprint_latest_for(100u, &got) == STFS_BLK_ERR_NO_FOOTPRINT,
               "B10 an overwritten identity is genuinely gone, not a fake hit");
        B10CHK(fail, stfs_defrag_footprint_latest_for(102u, &got) == STFS_BLK_OK && got.seq == 3u,
               "B10 latest_for still finds a retained entry");
        B10CHK(fail, stfs_defrag_footprint_at((uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS, &got)
               == STFS_BLK_ERR_NO_FOOTPRINT,
               "B10 index == SLOTS reports NO_FOOTPRINT");
    }

    /* ── ⑦ 身份未知：如实报缺口，不编 ──────────────────────────────── */
    b10_reset();
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 5000u, 6000u, st, 2u, 0u, 1u, 1u, 0u); /* file_id = 0 */
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    b10_state_seen(st, 2u);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_OK,
           "B10 unknown-identity call is OK");
    B10CHK(fail, res.footprint_registered == 1u && res.footprint_file_id == 0u &&
           res.footprint_identity_reported == 0u,
           "B10 unknown identity is reported as a gap, never invented");
    B10CHK(fail, g_sink_fp[0].file_id == 0u, "B10 the sink got file_id 0 verbatim");
    B10CHK(fail, stfs_defrag_footprint_at(0u, &got) == STFS_BLK_OK && got.seq == 1u &&
           got.file_id == 0u, "B10 chain walk by seq still works without an identity");

    /* ── ⑧ 负对照：旧的两个入口一个字节都没变（不许动旧断言） ──────── */
    b10_reset();
    init_states(st, 2);
    mk_defrag(&r, STFS_VOLUME_DATA, 7000u, 8000u, st, 2u, 0u, 1u, 1u, 0u);
    B10CHK(fail, stfs_defrag_block(&r, &res) == STFS_BLK_OK, "B10 legacy entry is OK");
    B10CHK(fail, res.trace.footprint_seq == 0u &&
           res.trace.action[1] == STFS_DEFRAG_ACT_FREE_OLD && res.trace.seq[1] == 2u &&
           res.trace.free_old_seq == 2u,
           "B10 legacy entry keeps FREE_OLD at seq 2 (old assertion untouched)");
    B10CHK(fail, res.footprint_registered == 0u && res.footprint_sink_calls == 0u &&
           res.footprint_unwired == 0u,
           "B10 legacy entry makes no footprint claim at all");
    init_states(st, 2);
    mk_wiring(&w, probe_target);
    B10CHK(fail, stfs_defrag_block_wired(&r, &w, &res) == STFS_BLK_OK, "B10 wired entry is OK");
    B10CHK(fail, res.trace.free_old_seq == 2u && res.trace.footprint_seq == 0u &&
           res.footprint_registered == 0u,
           "B10 wired entry is unchanged too (cross-package read compat)");
    B10CHK(fail, g_sink_calls == 0u, "B10 old entries never touch a sink");
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 0u &&
           stfs_defrag_footprint_total(&tot) == STFS_BLK_OK && tot == 0u,
           "B10 old entries never write the memory face");

    /* ── ⑨ clusters 装不下 ⇒ BADARG（绝不悄悄截断），不碰落地面 ────── */
    b10_reset();
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    mk_defrag(&r, STFS_VOLUME_DATA, 9000u, 10000u, 0, 0x100000000ull, 0u, 1u, 1u, 0u);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_ERR_BADARG,
           "B10 clusters overflow is BADARG (never truncated)");
    B10CHK(fail, g_sink_calls == 0u, "B10 clusters overflow never reaches the sink");

    if (!fail) printf("B10 PASS (footprint registered before FREE_OLD: %u checks, "
                      "sink observed USED states, unwired/refused fail-closed, "
                      "memory face capped at %u slots)\n",
                      g_b10_checks, (unsigned)STFS_DEFRAG_FOOTPRINT_SLOTS);
    else       g_fails++, printf("B10 FAIL\n");
}

/* ══════════════════════════════════════════════════════════════════════
 * B10-S4：**冷却闸门** —— 释放过的簇什么时候才可复用
 *
 * 纪律（本段要证的，不是要说的）：
 *   · **一个判词**：闸门本体、普通释放路径、整理释放路径三者读的是同一个
 *     `stfs_cooling_gate_eval()`，所以三者对**同一份入参**的判词必须逐字一致；
 *     这里用同一张四象限表把三条路径都跑一遍（不一致就是红）。
 *   · **口径与回收侧同一**：时间条件**含相等**、水位条件**严格低于**（与
 *     AC-70.13 的回收侧同口径）。边界值单独点名，钉住比较方向。
 *   · **没冷透就不可复用，且这是行为**：旧块转 DELAYED 后，用**分配器**的既有
 *     规则取证——`stfs_alloc_pick()` 真的扫不到它（AC-70.8）；冷透之后再由
 *     **同一个闸门**放回空闲，分配器立刻又能选中它。闭环，不是自述。
 *   · **没冷透不许记账成已释放**：trace 里**没有** `FREE_OLD`，
 *     `old_block_released == 0`、`old_block_readable == 1`（自洽性仍成立）。
 *   · **阈值缺省 ≠ 冷却 0**：阈值 0 ⇒ BADARG，两条路径都**一个簇不放**，
 *     整理路径更要求 `out` 一个字节都没被写（判定先于一切状态改动）。
 *   · **负对照**：旧面 / 脚印面 / 接线面完全不认闸门，行为一字不动。
 * ══════════════════════════════════════════════════════════════════════ */
#define B10C_COOL_STATES 3u
#define B10C_FP_STATES   4u

/* 四象限表（外加两条边界）。`both_ok` / `or_ok` 分别是 require_both = 1 / 0 的期望判词。 */
typedef struct b10c_case {
    uint64_t idle, idle_thr, usage, usage_thr;
    uint8_t  both_ok, or_ok;
} b10c_case_t;

static const b10c_case_t b10c_cases[] = {
    {  900u, 1000u, 100u, 500u, 0u, 1u },   /* 只满足水位 */
    { 1500u, 1000u, 600u, 500u, 0u, 1u },   /* 只满足时间 */
    { 1500u, 1000u, 100u, 500u, 1u, 1u },   /* 两者都满足 */
    {  500u, 1000u, 900u, 500u, 0u, 0u },   /* 两者都不满足 */
    { 1000u, 1000u, 100u, 500u, 1u, 1u },   /* 边界：时间**含相等** */
    { 1500u, 1000u, 500u, 500u, 0u, 1u }    /* 边界：水位**严格低于**（等于不算） */
};

static void init_delayed(stfs_cluster_state_t *s, uint64_t n) {
    uint64_t i;
    for (i = 0; i < n; ++i) s[i] = STFS_CLUSTER_DELAYED;
}

static uint64_t count_state(const stfs_cluster_state_t *s, uint64_t n,
                            stfs_cluster_state_t want) {
    uint64_t i, k = 0u;
    for (i = 0; i < n; ++i) if (s[i] == want) k++;
    return k;
}

static void mk_gate(stfs_cooling_gate_t *g, uint64_t idle, uint64_t idle_thr,
                    uint64_t usage, uint64_t usage_thr, uint8_t both) {
    int i;
    g->idle_ms = idle;
    g->idle_threshold_ms = idle_thr;
    g->usage_ratio_permille = usage;
    g->usage_threshold_permille = usage_thr;
    g->require_both = both;
    for (i = 0; i < 7; ++i) g->pad[i] = 0u;
}

static void mk_release(stfs_release_request_t *rq, stfs_cluster_state_t *st,
                       uint64_t n, uint64_t first, uint64_t count, uint8_t safe) {
    int i;
    rq->states = st;
    rq->state_count = n;
    rq->first_cluster = first;
    rq->cluster_count = count;
    rq->release_safe = safe;
    for (i = 0; i < 7; ++i) rq->pad[i] = 0u;
}

static void test_b10_cooling(void) {
    int fail = 0;
    stfs_cluster_state_t st[B10C_FP_STATES];
    stfs_cluster_state_t st2[B10C_FP_STATES];
    stfs_cluster_state_t st3[B10C_FP_STATES];
    stfs_cooling_gate_t g;
    stfs_release_request_t rq;
    stfs_release_result_t rr;
    stfs_defrag_request_t r;
    stfs_defrag_wiring_t w;
    stfs_defrag_footprint_wiring_t fw;
    stfs_defrag_result_t res;
    stfs_alloc_pick_request_t pr;
    stfs_alloc_pick_result_t pk;
    uint64_t k, n;
    uint8_t v, ok, usable;
    stfs_blk_status_t rc;

    /* ── 锚点：闸门结构宽度 ＋ 结果结构宽度不变（每字节都有名字、无隐式填充） ── */
    B10CHK(fail, (uint64_t)sizeof(stfs_cooling_gate_t) == 40u,
           "B10-S4 cooling gate struct is 40 bytes (no implicit padding)");
    B10CHK(fail, (uint64_t)sizeof(stfs_defrag_result_t) == 192u,
           "B10-S4 result struct width is unchanged (cross-package read compat)");

    /* ── ① 四象限表 × 三条路径：同一个判词 ──────────────────────────── */
    for (k = 0u; k < (uint64_t)(sizeof(b10c_cases) / sizeof(b10c_cases[0])); ++k) {
        uint8_t m;
        for (m = 0u; m < 2u; ++m) {
            uint8_t expect = m ? b10c_cases[k].both_ok : b10c_cases[k].or_ok;

            /* (a) 闸门本体 */
            mk_gate(&g, b10c_cases[k].idle, b10c_cases[k].idle_thr,
                    b10c_cases[k].usage, b10c_cases[k].usage_thr, m);
            v = 0x5Au;
            rc = stfs_cooling_gate_eval(&g, &v);
            B10CHK(fail, rc == STFS_BLK_OK && v == expect,
                   "B10-S4 gate body: verdict matches the quadrant table");

            /* (b) 普通释放路径。`release_safe = 1`（条件已满足）也绕不过闸门：
             *     判词只由闸门决定。放 → 整段转空闲；不放 → 整段仍延迟、结果区未触碰。 */
            init_delayed(st, B10C_COOL_STATES);
            mk_release(&rq, st, B10C_COOL_STATES, 0u, B10C_COOL_STATES, 1u);
            rr.first_cluster = 0xABCDEFull;
            rr.released_clusters = 0x123456ull;
            rc = stfs_delayed_release_cooled(&rq, &g, &rr);
            if (expect != 0u) {
                B10CHK(fail, rc == STFS_BLK_OK &&
                       rr.first_cluster == 0u && rr.released_clusters == B10C_COOL_STATES &&
                       count_state(st, B10C_COOL_STATES, STFS_CLUSTER_FREE) == B10C_COOL_STATES &&
                       count_state(st, B10C_COOL_STATES, STFS_CLUSTER_DELAYED) == 0u,
                       "B10-S4 ordinary release: cooled ⇒ the whole range goes FREE");
            } else {
                B10CHK(fail, rc == STFS_BLK_ERR_NOT_RELEASABLE &&
                       rr.first_cluster == 0xABCDEFull && rr.released_clusters == 0x123456ull &&
                       count_state(st, B10C_COOL_STATES, STFS_CLUSTER_DELAYED) == B10C_COOL_STATES,
                       "B10-S4 ordinary release: not cooled ⇒ not one cluster, result untouched");
            }

            /* (c) 整理释放路径：同一个判词。冷透 ⇒ 旧块 FREE ＋ trace 落 FREE_OLD(3)；
             *     没冷透 ⇒ 旧块 DELAYED，trace 里**没有** FREE_OLD（不记账成已释放）。 */
            b10_reset();
            init_states(st2, B10C_FP_STATES);
            mk_defrag(&r, STFS_VOLUME_DATA, 300u + k, 400u + k, st2, B10C_FP_STATES,
                      0u, 1u, 1u, 0u);
            r.file_id = 11u;
            mk_wiring(&w, probe_target);
            mk_fp_wiring(&fw, b10_sink);
            rc = stfs_defrag_block_cooled(&r, &w, &fw, &g, &res);
            if (expect != 0u) {
                B10CHK(fail, rc == STFS_BLK_OK && res.cooling_checked == 1u &&
                       res.cooling_reusable == 1u && res.delayed_to_cool == 0u &&
                       res.old_block_released == 1u && res.old_block_readable == 0u &&
                       res.trace.free_old_seq == 3u &&
                       count_state(st2, B10C_FP_STATES, STFS_CLUSTER_FREE) == B10C_FP_STATES,
                       "B10-S4 cooled defrag: cooled ⇒ FREE ＋ FREE_OLD(3) on the trace");
            } else {
                B10CHK(fail, rc == STFS_BLK_OK && res.cooling_checked == 1u &&
                       res.cooling_reusable == 0u && res.delayed_to_cool == 1u &&
                       res.old_block_released == 0u && res.old_block_readable == 1u &&
                       res.trace.count == 2u && res.trace.free_old_seq == 0u &&
                       count_state(st2, B10C_FP_STATES, STFS_CLUSTER_DELAYED) == B10C_FP_STATES &&
                       count_state(st2, B10C_FP_STATES, STFS_CLUSTER_USED) == 0u,
                       "B10-S4 cooled defrag: not cooled ⇒ DELAYED and no FREE_OLD at all");
                B10CHK(fail, stfs_defrag_state_consistent(&res, &ok) == STFS_BLK_OK && ok == 1u,
                       "B10-S4 not cooled: invariant still holds (old block readable, no dangling ref)");
            }
            B10CHK(fail, res.footprint_registered == 1u &&
                   stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 1u,
                   "B10-S4 cooled defrag: the footprint (old → new) is registered either way");
        }
    }

    /* 闸门放行 ≠ 放行一切：既有的 `release_safe` 校验仍在（旧语义一字不动）。 */
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    init_delayed(st, B10C_COOL_STATES);
    mk_release(&rq, st, B10C_COOL_STATES, 0u, B10C_COOL_STATES, 0u);
    rr.first_cluster = 0xDEADull;
    rr.released_clusters = 0xDEADull;
    B10CHK(fail, stfs_delayed_release_cooled(&rq, &g, &rr) == STFS_BLK_ERR_NOT_RELEASABLE &&
           rr.first_cluster == 0xDEADull && rr.released_clusters == 0xDEADull &&
           count_state(st, B10C_COOL_STATES, STFS_CLUSTER_DELAYED) == B10C_COOL_STATES,
           "B10-S4 cooled but release_safe == 0: the pre-existing check still says no");

    /* ── ② 边界口径单独点名（与 AC-70.13 回收侧**同一比较方向**） ────── */
    mk_gate(&g, 1000u, 1000u, 0u, 500u, 1u);
    v = 0x5Au;
    B10CHK(fail, stfs_cooling_gate_eval(&g, &v) == STFS_BLK_OK && v == 1u,
           "B10-S4 time boundary: reaching the threshold counts as cooled (same as reclaim)");
    mk_gate(&g, 1000u, 500u, 500u, 500u, 1u);
    v = 0x5Au;
    B10CHK(fail, stfs_cooling_gate_eval(&g, &v) == STFS_BLK_OK && v == 0u,
           "B10-S4 usage boundary: exactly at the threshold is NOT below it (same as reclaim)");
    g.require_both = 0u;
    v = 0x5Au;
    B10CHK(fail, stfs_cooling_gate_eval(&g, &v) == STFS_BLK_OK && v == 1u,
           "B10-S4 usage boundary under OR: the time condition alone still releases");

    /* ── ③ 延迟复用闭环：释放 → 没冷透（不可复用）→ 冷透 → 可复用 ───────
     * "不可复用"不用本包自述，而用**分配器**的既有规则取证。 */
    b10_reset();
    init_states(st3, B10C_FP_STATES);
    mk_defrag(&r, STFS_VOLUME_DATA, 700u, 800u, st3, B10C_FP_STATES, 0u, 1u, 1u, 0u);
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 100u, 10000u, 100u, 500u, 1u);      /* 没冷透 */
    B10CHK(fail, stfs_defrag_block_cooled(&r, &w, &fw, &g, &res) == STFS_BLK_OK &&
           res.delayed_to_cool == 1u && res.old_block_released == 0u,
           "B10-S4 closure: not cooled ⇒ the old block is parked as DELAYED");
    pr.states = st3;
    pr.state_count = B10C_FP_STATES;
    pr.start_cluster = 0u;
    pk.cluster = 0xDEADull;
    pk.scanned = 0xDEADull;
    B10CHK(fail, stfs_alloc_pick(&pr, &pk) == STFS_BLK_ERR_NO_FREE &&
           pk.cluster == 0xDEADull && pk.scanned == 0xDEADull,
           "B10-S4 closure: the allocator never hands out a DELAYED cluster (AC-70.8)");
    B10CHK(fail, stfs_alloc_cluster_usable(STFS_CLUSTER_DELAYED, &usable) == STFS_BLK_OK &&
           usable == 0u, "B10-S4 closure: DELAYED reports not-usable verbatim");
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);    /* 冷透了 */
    mk_release(&rq, st3, B10C_FP_STATES, 0u, B10C_FP_STATES, 1u);
    rr.first_cluster = 0xDEADull;
    rr.released_clusters = 0xDEADull;
    B10CHK(fail, stfs_delayed_release_cooled(&rq, &g, &rr) == STFS_BLK_OK &&
           rr.first_cluster == 0u && rr.released_clusters == B10C_FP_STATES &&
           count_state(st3, B10C_FP_STATES, STFS_CLUSTER_FREE) == B10C_FP_STATES,
           "B10-S4 closure: after cooling the same clusters go back FREE (same gate)");
    B10CHK(fail, stfs_alloc_pick(&pr, &pk) == STFS_BLK_OK && pk.cluster == 0u,
           "B10-S4 closure: the cooled cluster is reusable again (allocator picks it)");

    /* ── ④ 阈值缺省 ⇒ BADARG（0 **不是**"冷却期 0"）＋ 两条路径都不放 ─── */
    mk_gate(&g, 99999u, 0u, 0u, 500u, 1u);
    v = 0x5Au;
    B10CHK(fail, stfs_cooling_gate_eval(&g, &v) == STFS_BLK_ERR_BADARG && v == 0x5Au,
           "B10-S4 missing idle threshold is BADARG, verdict untouched (0 is not cooled)");
    mk_gate(&g, 99999u, 10000u, 0u, 0u, 1u);
    v = 0x5Au;
    B10CHK(fail, stfs_cooling_gate_eval(&g, &v) == STFS_BLK_ERR_BADARG && v == 0x5Au,
           "B10-S4 missing usage threshold is BADARG too (both thresholds are required)");
    mk_gate(&g, 99999u, 10000u, 0u, 500u, 2u);
    v = 0x5Au;
    B10CHK(fail, stfs_cooling_gate_eval(&g, &v) == STFS_BLK_ERR_BADARG && v == 0x5Au,
           "B10-S4 require_both must be 0/1 (out of range is BADARG, never an implicit OR)");
    B10CHK(fail, stfs_cooling_gate_eval(0, &v) == STFS_BLK_ERR_BADARG,
           "B10-S4 a NULL gate is BADARG (there is no implicit default)");
    mk_gate(&g, 99999u, 10000u, 0u, 500u, 1u);
    B10CHK(fail, stfs_cooling_gate_eval(&g, 0) == STFS_BLK_ERR_BADARG,
           "B10-S4 a NULL verdict pointer is BADARG");
    mk_gate(&g, 99999u, 0u, 0u, 500u, 1u);          /* 坏闸门（阈值缺省） */
    init_delayed(st, B10C_COOL_STATES);
    mk_release(&rq, st, B10C_COOL_STATES, 0u, B10C_COOL_STATES, 1u);
    rr.first_cluster = 0xDEADull;
    rr.released_clusters = 0xDEADull;
    B10CHK(fail, stfs_delayed_release_cooled(&rq, &g, &rr) == STFS_BLK_ERR_BADARG &&
           rr.first_cluster == 0xDEADull && rr.released_clusters == 0xDEADull &&
           count_state(st, B10C_COOL_STATES, STFS_CLUSTER_DELAYED) == B10C_COOL_STATES,
           "B10-S4 ordinary release, malformed gate: BADARG and nothing released");
    {
        uint64_t j;
        uint8_t touched = 0u;
        unsigned char *p = (unsigned char *)&res;
        b10_reset();
        init_states(st2, B10C_FP_STATES);
        mk_defrag(&r, STFS_VOLUME_DATA, 900u, 1000u, st2, B10C_FP_STATES, 0u, 1u, 1u, 0u);
        mk_wiring(&w, probe_target);
        mk_fp_wiring(&fw, b10_sink);
        for (j = 0u; j < (uint64_t)sizeof(res); ++j) p[j] = 0xCDu;
        B10CHK(fail, stfs_defrag_block_cooled(&r, &w, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
               "B10-S4 cooled defrag, malformed gate: BADARG");
        for (j = 0u; j < (uint64_t)sizeof(res); ++j) if (p[j] != 0xCDu) touched = 1u;
        B10CHK(fail, touched == 0u,
               "B10-S4 the gate is judged before anything else: out untouched (not one byte)");
        B10CHK(fail, g_sink_calls == 0u &&
               count_state(st2, B10C_FP_STATES, STFS_CLUSTER_USED) == B10C_FP_STATES,
               "B10-S4 malformed gate: no footprint registered, no cluster touched");
    }
    B10CHK(fail, stfs_delayed_release_cooled(&rq, &g, 0) == STFS_BLK_ERR_BADARG,
           "B10-S4 a NULL result pointer is BADARG");

    /* ── ⑤ 冷却面未接线（闸门为空）⇒ 红：不许"没接线"冒充"冷透了" ────── */
    init_states(st2, B10C_FP_STATES);
    mk_defrag(&r, STFS_VOLUME_DATA, 1050u, 1060u, st2, B10C_FP_STATES, 0u, 1u, 1u, 0u);
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    B10CHK(fail, stfs_defrag_block_cooled(&r, &w, &fw, 0, &res) == STFS_BLK_ERR_NOT_WIRED &&
           res.cooling_unwired == 1u && res.cooling_checked == 0u &&
           res.cooling_reusable == 0u && res.delayed_to_cool == 0u &&
           res.footprint_unwired == 0u && res.migrated == 0u &&
           res.old_block_released == 0u && res.trace.count == 0u &&
           count_used(st2, B10C_FP_STATES) == B10C_FP_STATES,
           "B10-S4 unwired cooling face: red, nothing migrated, nothing released");

    /* ── ⑥ 逐点中断：冷却判定**只属于释放这一步**，没走到就记 0 ───────── */
    b10_reset();
    init_states(st2, B10C_FP_STATES);
    mk_defrag(&r, STFS_VOLUME_DATA, 1100u, 1200u, st2, B10C_FP_STATES, 0u, 1u, 1u, 1u);
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);    /* 冷透了，但被中断挡在释放之前 */
    B10CHK(fail, stfs_defrag_block_cooled(&r, &w, &fw, &g, &res) == STFS_BLK_OK &&
           res.interrupted == 1u && res.cooling_checked == 0u &&
           res.cooling_reusable == 0u && res.delayed_to_cool == 0u &&
           res.old_block_released == 0u && res.trace.free_old_seq == 0u,
           "B10-S4 interrupt: the release decision never happened, so it is reported as 0");
    B10CHK(fail, res.footprint_registered == 1u && res.trace.count == 2u &&
           count_used(st2, B10C_FP_STATES) == B10C_FP_STATES,
           "B10-S4 interrupt: footprint registered, old block untouched (gate not applied yet)");

    /* ── ⑦ 负对照：旧面 / 脚印面**没有**闸门这回事，行为一字不动 ──────── */
    b10_reset();
    init_states(st2, B10C_FP_STATES);
    mk_defrag(&r, STFS_VOLUME_DATA, 1300u, 1400u, st2, B10C_FP_STATES, 0u, 1u, 1u, 0u);
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    B10CHK(fail, stfs_defrag_block_footprinted(&r, &w, &fw, &res) == STFS_BLK_OK &&
           res.old_block_released == 1u && res.trace.free_old_seq == 3u &&
           res.cooling_checked == 0u && res.cooling_reusable == 0u &&
           res.delayed_to_cool == 0u && res.cooling_unwired == 0u &&
           count_state(st2, B10C_FP_STATES, STFS_CLUSTER_FREE) == B10C_FP_STATES,
           "B10-S4 negative control: the footprint face has no gate (releases as before)");
    init_states(st2, B10C_FP_STATES);
    mk_defrag(&r, STFS_VOLUME_DATA, 1500u, 1600u, st2, B10C_FP_STATES, 0u, 1u, 1u, 0u);
    B10CHK(fail, stfs_defrag_block(&r, &res) == STFS_BLK_OK &&
           res.trace.free_old_seq == 2u && res.old_block_released == 1u &&
           res.cooling_checked == 0u && res.delayed_to_cool == 0u,
           "B10-S4 negative control: the legacy entry is untouched by the gate");
    B10CHK(fail, stfs_defrag_block_wired(&r, &w, &res) == STFS_BLK_OK &&
           res.trace.free_old_seq == 2u && res.old_block_released == 1u &&
           res.cooling_checked == 0u,
           "B10-S4 negative control: the wired entry is untouched too");

    /* ── ⑧ 内核闸门路径：不迁移 ⇒ 不发生冷却判定；但入参**合法性**与
     *       **是否接线**仍然先判（坏闸门不许借"反正没搬"而变绿） ──────── */
    b10_reset();
    init_states(st2, B10C_FP_STATES);
    mk_defrag(&r, STFS_VOLUME_BOOTABLE, 1700u, 1800u, st2, B10C_FP_STATES, 1u, 1u, 1u, 0u);
    mk_wiring(&w, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    B10CHK(fail, stfs_defrag_block_cooled(&r, &w, &fw, &g, &res) == STFS_BLK_OK &&
           res.migrated == 0u && res.cooling_checked == 0u && res.delayed_to_cool == 0u &&
           res.old_block_released == 0u && res.footprint_registered == 0u &&
           count_used(st2, B10C_FP_STATES) == B10C_FP_STATES,
           "B10-S4 kernel gate: no migration ⇒ no release decision, kernel file untouched");
    mk_gate(&g, 20000u, 0u, 100u, 500u, 1u);        /* 坏闸门 */
    B10CHK(fail, stfs_defrag_block_cooled(&r, &w, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
           "B10-S4 kernel gate: a malformed gate is red up front (no 'not migrating' excuse)");
    B10CHK(fail, stfs_defrag_block_cooled(&r, &w, &fw, 0, &res) == STFS_BLK_ERR_NOT_WIRED &&
           res.cooling_unwired == 1u,
           "B10-S4 kernel gate: an unwired cooling face is red even when nothing migrates");

    if (!fail) printf("B10-S4 PASS (one cooling verdict shared by both release paths: %u checks, "
                      "not-cooled ⇒ DELAYED stays unreusable, no FREE_OLD on the trace)\n",
                      g_b10_checks);
    else       g_fails++, printf("B10-S4 FAIL\n");
}

/* ══════════════════════════════════════════════════════════════════════
 * B10-R：**回收面**（删除 / 回收 / 压力抢占）—— 五条判据，逐条带反向自检
 *
 * 这一面回答的是"块被**归还**时有没有留脚印"，而不是"搬动时有没有"。
 * 五条判据（任务书原样，一条都不许放宽）：
 *   ① 删除一个文件 ⇒ 脚印序列里出现对应记录（seq / old_lba / file_id 可核）；
 *   ② 冷却闸门未到 ⇒ 该簇**不可被重新分配**（用分配器的既有规则取证，不是自述）；
 *   ③ 冷却已到 ⇒ 可重新分配（同一个闸门放行后，分配器立刻能选中它）；
 *   ④ 压力场景 ⇒ 允许抢占，**但脚印仍登记**（kind = PREEMPT）；
 *   ⑤ **反向自检**：去掉脚印登记 ⇒ 判据 1 必须 FAIL（证明判据本身能区分）。
 *
 * 第 ⑤ 条是本段的**核心**：判据 1 抽成函数 `b10r_criterion1()`，同一个函数既要在
 * 脚印路径上 PASS，也必须在**没登记脚印**的旧路径上 FAIL。两条都 PASS ⇒ 判据没牙
 * ⇒ 这里直接判红（"看起来绿但其实没测"正是本项目明令禁止的失败形态）。
 * ══════════════════════════════════════════════════════════════════════ */
#define B10R_STATES 8u

/**
 * **判据 1 的判据本身**：脚印序列里能不能核到"某文件的那一块被归还过"。
 * 抽成函数纯粹为了反向自检（见 ⑤）：同一份判据必须在两条路径上给出**不同**结论。
 */
static int b10r_criterion1(uint64_t file_id, uint64_t old_lba, uint64_t clusters) {
    stfs_defrag_footprint_t fp;

    if (stfs_defrag_footprint_latest_for(file_id, &fp) != STFS_BLK_OK) {
        return 0;                       /* 序列里根本没有这个身份的脚印 */
    }
    if (fp.file_id != file_id) return 0;
    if (fp.old_lba != old_lba) return 0;
    /* 归还 = 没有新块。G70-11（人类 2026-11-11 裁定）："无对象"是 STFS_CLUSTER_NONE（全 1），
     * **不是 0** —— 簇号 0 是合法簇号，拿 0 当哨兵会让"归还"与"搬到簇 0"不可区分。 */
    if (fp.new_lba != STFS_CLUSTER_NONE) return 0;
    if (fp.clusters != clusters) return 0;
    return 1;
}

static void mk_free(stfs_free_footprint_request_t *r, stfs_cluster_state_t *st, uint64_t n,
                    uint64_t cluster, uint64_t clusters, uint64_t file_id, uint8_t preempt) {
    int i;

    r->states = st;
    r->state_count = n;
    r->cluster = cluster;
    r->clusters = clusters;
    r->file_id = file_id;
    r->preempt = preempt;
    for (i = 0; i < 7; ++i) r->pad[i] = 0u;
}

/* 把结果结构整块涂成可辨认的填充字节：用来判"失败时 out 一个字节都没被写"。 */
static int result_untouched(const stfs_free_footprint_result_t *res, uint8_t pat) {
    const uint8_t *p = (const uint8_t *)res;
    uint32_t i;

    for (i = 0u; i < (uint32_t)sizeof(*res); ++i) {
        if (p[i] != pat) return 0;
    }
    return 1;
}

static void test_b10r_reclaim(void) {
    int fail = 0;
    stfs_cluster_state_t st[B10R_STATES];
    stfs_cluster_state_t st2[B10R_STATES];
    stfs_cooling_gate_t g;
    stfs_defrag_footprint_wiring_t fw;
    stfs_free_footprint_request_t rq;
    stfs_free_footprint_result_t res;
    stfs_release_request_t rrq;
    stfs_release_result_t rres;
    stfs_alloc_pick_request_t pr;
    stfs_alloc_pick_result_t pk;
    stfs_defrag_footprint_t fp;
    uint64_t n = 0u;
    uint8_t usable = 0x5Au;

    /* ── 锚点：kind 取值域与卷属性不重叠（搬动面原样）、错误码未改 ───────── */
    B10CHK(fail, (int)STFS_FP_KIND_MOVE_DATA == (int)STFS_VOLUME_DATA &&
                 (int)STFS_FP_KIND_MOVE_BOOTABLE == (int)STFS_VOLUME_BOOTABLE,
           "B10-R move kinds keep the volume-kind values (old face untouched)");
    B10CHK(fail, (int)STFS_FP_KIND_RELEASE == 4 && (int)STFS_FP_KIND_PREEMPT == 5,
           "B10-R reclaim kinds sit outside the volume-kind domain (0/1 only)");
    B10CHK(fail, (int)STFS_BLK_ERR_NO_FOOTPRINT == 17,
           "B10-R reuses the existing error code (nothing renumbered)");

    /* ── 判据 ①：归还 ⇒ 脚印序列里有这一条（seq / old_lba / file_id 可核）── */
    b10_reset();
    init_states(st, B10R_STATES);
    mk_free(&rq, st, B10R_STATES, 3u, 2u, 0x1234u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);       /* 冷透了 */
    b10_state_seen(st, B10R_STATES);                   /* 让落地面复核"登记那一刻" */
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_OK,
           "B10-R (1) reclaim with a cooled gate is OK");
    B10CHK(fail, res.footprint_registered == 1u && res.footprint_seq == 1u,
           "B10-R (1) footprint registered, first seq is 1");
    B10CHK(fail, res.footprint_identity_reported == 1u,
           "B10-R (1) identity reported (caller gave file_id)");
    B10CHK(fail, res.cooling_checked == 1u && res.cooling_reusable == 1u &&
                 res.state_written == 1u && res.released_clusters == 2u &&
                 res.delayed_clusters == 0u,
           "B10-R (1) cooled => released two clusters, no delay");
    B10CHK(fail, st[3] == STFS_CLUSTER_FREE && st[4] == STFS_CLUSTER_FREE &&
                 count_used(st, B10R_STATES) == B10R_STATES - 2u,
           "B10-R (1) the two clusters really went FREE");
    B10CHK(fail, g_sink_calls == 1u && g_sink_fp[0].old_lba == 3u &&
                 g_sink_fp[0].new_lba == STFS_CLUSTER_NONE && g_sink_fp[0].file_id == 0x1234u &&
                 g_sink_fp[0].kind == (uint32_t)STFS_FP_KIND_RELEASE &&
                 g_sink_fp[0].clusters == 2u,
           "B10-R (1) sink payload: old block, no new block (sentinel, NOT 0), identity, RELEASE");
    B10CHK(fail, g_sink_used_at[0] == B10R_STATES,
           "B10-R (1) at registration time the block was still USED (order is behaviour)");
    B10CHK(fail, b10r_criterion1(0x1234u, 3u, 2u) == 1,
           "B10-R (1) the memory face can walk back to {old block, owner}");
    B10CHK(fail, stfs_defrag_footprint_latest_for(0x1234u, &fp) == STFS_BLK_OK &&
                 fp.seq == 1u && fp.kind == (uint32_t)STFS_FP_KIND_RELEASE,
           "B10-R (1) by-identity lookup finds the same entry");

    /* ── 判据 ②：冷却未到 ⇒ 该簇不可被重新分配（分配器规则取证） ───────── */
    b10_reset();
    init_states(st2, B10R_STATES);
    mk_free(&rq, st2, B10R_STATES, 5u, 2u, 0x2222u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 500u, 1000u, 900u, 500u, 1u);          /* 两个条件都不满足 */
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_OK,
           "B10-R (2) not-cooled reclaim is still OK (delayed is not an error)");
    B10CHK(fail, res.cooling_checked == 1u && res.cooling_reusable == 0u &&
                 res.preempted == 0u && res.released_clusters == 0u &&
                 res.delayed_clusters == 2u,
           "B10-R (2) not cooled => nothing released, two clusters delayed");
    B10CHK(fail, res.footprint_registered == 1u,
           "B10-R (2) the footprint was registered even though nothing was released");
    B10CHK(fail, st2[5] == STFS_CLUSTER_DELAYED && st2[6] == STFS_CLUSTER_DELAYED,
           "B10-R (2) the clusters are DELAYED (not FREE)");
    usable = 0x5Au;
    B10CHK(fail, stfs_alloc_cluster_usable(STFS_CLUSTER_DELAYED, &usable) == STFS_BLK_OK &&
                 usable == 0u,
           "B10-R (2) the allocator rule says DELAYED is not usable");
    pr.states = st2; pr.state_count = B10R_STATES; pr.start_cluster = 5u;
    B10CHK(fail, stfs_alloc_pick(&pr, &pk) == STFS_BLK_ERR_NO_FREE,
           "B10-R (2) the allocator really cannot hand out the cooled-down clusters");

    /* ── 判据 ③：冷却已到 ⇒ 可重新分配 ─────────────────────────────── */
    mk_release(&rrq, st2, B10R_STATES, 5u, 2u, 1u);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);       /* 现在冷透了 */
    B10CHK(fail, stfs_delayed_release_cooled(&rrq, &g, &rres) == STFS_BLK_OK &&
                 rres.released_clusters == 2u,
           "B10-R (3) the same gate releases the delayed clusters once cooled");
    usable = 0x5Au;
    B10CHK(fail, stfs_alloc_cluster_usable(STFS_CLUSTER_FREE, &usable) == STFS_BLK_OK &&
                 usable == 1u,
           "B10-R (3) the allocator rule says FREE is usable again");
    pr.states = st2; pr.state_count = B10R_STATES; pr.start_cluster = 5u;
    B10CHK(fail, stfs_alloc_pick(&pr, &pk) == STFS_BLK_OK && pk.cluster == 5u,
           "B10-R (3) the allocator hands the cluster out again after cooling");

    /* ── 判据 ④：压力场景 ⇒ 允许抢占，**但脚印仍登记**（kind = PREEMPT）──── */
    b10_reset();
    init_states(st2, B10R_STATES);
    mk_free(&rq, st2, B10R_STATES, 1u, 3u, 0x4444u, 1u);   /* preempt = 1 */
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 500u, 1000u, 900u, 500u, 1u);              /* 没冷透 */
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_OK,
           "B10-R (4) pressure preemption is OK");
    B10CHK(fail, res.cooling_reusable == 0u && res.preempted == 1u &&
                 res.released_clusters == 3u && res.delayed_clusters == 0u,
           "B10-R (4) not cooled but preemption wins (storability over recoverability)");
    B10CHK(fail, res.footprint_registered == 1u &&
                 res.kind == (uint32_t)STFS_FP_KIND_PREEMPT,
           "B10-R (4) the footprint is still registered and marked PREEMPT");
    B10CHK(fail, g_sink_calls == 1u && g_sink_fp[0].kind == (uint32_t)STFS_FP_KIND_PREEMPT &&
                 g_sink_fp[0].old_lba == 1u && g_sink_fp[0].new_lba == STFS_CLUSTER_NONE,
           "B10-R (4) the persistent face also carries PREEMPT (no erasure)");
    B10CHK(fail, stfs_defrag_footprint_latest_for(0x4444u, &fp) == STFS_BLK_OK &&
                 fp.kind == (uint32_t)STFS_FP_KIND_PREEMPT && fp.old_lba == 1u,
           "B10-R (4) the memory face says who owned it and why it went");
    B10CHK(fail, st2[1] == STFS_CLUSTER_FREE && st2[3] == STFS_CLUSTER_FREE,
           "B10-R (4) preemption really put the clusters back into the free pool");

    /* ── 判据 ⑤：**反向自检** —— 去掉脚印登记 ⇒ 判据 ① 必须 FAIL ─────── */
    b10_reset();
    init_states(st, B10R_STATES);
    mk_free(&rq, st, B10R_STATES, 2u, 1u, 0x5555u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_OK,
           "B10-R (5) positive control: the footprint path is OK");
    B10CHK(fail, b10r_criterion1(0x5555u, 2u, 1u) == 1,
           "B10-R (5) positive control: criterion 1 PASSes where a footprint exists");

    /* 同一次归还，走**老的延迟释放路径**（等价于"去掉脚印登记"）：状态照样变 FREE，
     * 但脚印序列里**什么都没有** ⇒ 同一个判据函数必须给出 0。 */
    b10_reset();
    init_delayed(st2, B10R_STATES);                    /* 老路径只放"已延迟"的簇 */
    mk_release(&rrq, st2, B10R_STATES, 6u, 1u, 1u);
    B10CHK(fail, stfs_delayed_release(&rrq, &rres) == STFS_BLK_OK &&
                 rres.released_clusters == 1u && st2[6] == STFS_CLUSTER_FREE,
           "B10-R (5) negative control: the old path still releases the cluster");
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 0u,
           "B10-R (5) negative control: no footprint was registered at all");
    if (b10r_criterion1(0x5555u, 6u, 1u) != 0) {
        printf("  FAIL B10-R (5) the criterion has NO teeth: it passes without any footprint\n");
        fail = 1;
        g_b10_checks++;
    } else {
        g_b10_checks++;
    }

    /* ── fail-closed：未接线 / 落地面拒绝 / 填错 / 越界 / 状态不合规 ─────── */
    b10_reset();
    init_states(st, B10R_STATES);
    mk_free(&rq, st, B10R_STATES, 4u, 2u, 9u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    B10CHK(fail, stfs_free_footprinted(&rq, 0, &g, &res) == STFS_BLK_ERR_NOT_WIRED &&
                 res.footprint_unwired == 1u && res.footprint_registered == 0u,
           "B10-R unwired footprint face is red (NOT_WIRED)");
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, 0, &res) == STFS_BLK_ERR_NOT_WIRED &&
                 res.cooling_unwired == 1u,
           "B10-R unwired cooling face is red (NOT_WIRED)");
    B10CHK(fail, count_used(st, B10R_STATES) == B10R_STATES,
           "B10-R unwired faces: not a single cluster was touched");
    fw.reserved0 = 1u;
    memset(&res, 0x5A, sizeof(res));
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG &&
                 result_untouched(&res, 0x5Au),
           "B10-R a malformed wiring struct is BADARG and writes nothing");
    mk_fp_wiring(&fw, b10_sink);
    g_sink_mode = STFS_BLK_ERR_SINK;
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_SINK &&
                 res.footprint_failed == 1u && res.footprint_registered == 0u,
           "B10-R a refusing sink is passed through verbatim (footprint_failed)");
    B10CHK(fail, count_used(st, B10R_STATES) == B10R_STATES &&
                 stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 0u,
           "B10-R refusing sink: no cluster released and the memory face stays empty");
    g_sink_mode = STFS_BLK_OK;
    mk_gate(&g, 20000u, 0u, 100u, 500u, 1u);           /* 阈值缺省 */
    memset(&res, 0x5A, sizeof(res));
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG &&
                 result_untouched(&res, 0x5Au),
           "B10-R a threshold-less gate is BADARG (0 is not 'cooled'), out untouched");
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    mk_free(&rq, st, B10R_STATES, 7u, 4u, 9u, 0u);
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_RANGE,
           "B10-R an out-of-table range is RANGE (no truncation)");
    /* G70-11（人类 2026-11-11 裁定）：**簇号 0 是合法簇号**，不再是"无对象"。
     * 旧断言（cluster 0 ⇒ BADARG）随裁定一起作废；正例见 test_g70_11_cluster_zero()。
     * 这里保留"0 簇数"这条闸门（放 0 个不算成功），并把 0 簇号的语义钉成"合法"。 */
    mk_free(&rq, st, B10R_STATES, 0u, 1u, 9u, 0u);
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) != STFS_BLK_ERR_BADARG,
           "G70-11 cluster 0 is a LEGAL cluster number (no longer BADARG)");
    mk_free(&rq, st, B10R_STATES, 0u, 0u, 9u, 0u);
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
           "G70-11 clusters == 0 is still BADARG (free-0-clusters guard untouched)");
    mk_free(&rq, st, B10R_STATES, 1u, 1u, 9u, 0u);
    rq.clusters = (uint64_t)0x100000000u;              /* 装不进脚印的 u32 */
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
           "B10-R clusters that do not fit the u32 field are BADARG (never truncated)");
    st[1] = STFS_CLUSTER_FREE;
    mk_free(&rq, st, B10R_STATES, 1u, 1u, 9u, 0u);
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_STATE,
           "B10-R reclaiming an already FREE cluster is STATE (never a silent no-op)");
    init_states(st, B10R_STATES);
    mk_free(&rq, st, B10R_STATES, 1u, 1u, 9u, 2u);
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
           "B10-R preempt is a boolean (2 is not implied to mean yes)");

    /* ── 通道面（states == NULL）：只登记脚印 + 给判词，**不谎称已放** ─── */
    b10_reset();
    mk_free(&rq, 0, 0u, 6u, 2u, 0x6666u, 0u);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_OK &&
                 res.state_written == 0u && res.released_clusters == 0u &&
                 res.delayed_clusters == 0u && res.cooling_reusable == 1u &&
                 res.footprint_registered == 1u,
           "B10-R channel face (no state table): footprint + verdict, no false 'released'");
    B10CHK(fail, b10r_criterion1(0x6666u, 6u, 2u) == 1,
           "B10-R channel face: the footprint is still walkable by identity");

    if (!fail) printf("B10-R PASS (reclaim carries a footprint too: %u checks, "
                      "not-cooled stays unreusable, preemption still leaves a trace, "
                      "the criterion FAILs when the footprint is removed)\n",
                      g_b10_checks);
    else       g_fails++, printf("B10-R FAIL\n");
}

/* ══════════════════════════════════════════════════════════════════════
 * G70-11（人类 2026-11-11 裁定）：**簇号 0 是合法簇号**，"无对象"用 STFS_CLUSTER_NONE。
 *
 * 旧写法把 0 当"无对象"：回收面入口直接 req->cluster == 0u ⇒ BADARG，
 * 于是**卷首簇一旦被分配出去就永远无法通过 B10 回收面释放**（生产分配器的可分配区
 * 首簇就是 0，见 tools/stfs_use.c:1175）。
 *
 * 判据（人类给的两条）：
 *   ① 卷首簇（cluster == 0）经回收面释放**必须成功**；
 *   ② 负对照：哨兵若改回 0，**回收面与"搬到簇 0"就不可区分** ⇒ 本用例必须红。
 *      故这里同时造"回收簇 0"与"搬到簇 0"两条脚印，断言它们的 new_lba 互不相等、
 *      且回收面那条恰为 STFS_CLUSTER_NONE。哨兵改回 0 时前者会变成 0，断言立刻红。
 * ══════════════════════════════════════════════════════════════════ */
static void test_g70_11_cluster_zero(void) {
    int fail = 0;
    stfs_cluster_state_t st[B10R_STATES];
    stfs_cluster_state_t st_mv[B10R_STATES];
    stfs_cooling_gate_t g;
    stfs_defrag_footprint_wiring_t fw;
    stfs_free_footprint_request_t rq;
    stfs_free_footprint_result_t res;
    stfs_defrag_request_t dq;
    stfs_defrag_result_t dres;
    stfs_defrag_wiring_t dw;
    stfs_defrag_footprint_t fp;
    uint64_t recycle_new_lba;
    uint64_t move_new_lba;

    printf("== 包 70 G70-11：簇号 0 是合法簇号（哨兵 STFS_CLUSTER_NONE）==\n");

    B10CHK(fail, STFS_CLUSTER_NONE != (uint64_t)0u,
           "G70-11 sentinel is NOT 0 (cluster 0 is a legal cluster number)");
    B10CHK(fail, STFS_CLUSTER_NONE == ((uint64_t)~(uint64_t)0),
           "G70-11 sentinel is all-ones (same value as the API STFS_CLUSTER_NONE)");

    b10_reset();
    init_states(st, B10R_STATES);
    st[0] = STFS_CLUSTER_USED;
    st[1] = STFS_CLUSTER_USED;
    st[2] = STFS_CLUSTER_USED;
    st[3] = STFS_CLUSTER_USED;
    mk_free(&rq, st, B10R_STATES, 0u, 4u, 0x77u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    b10_state_seen(st, B10R_STATES);
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_OK,
           "G70-11 (1) reclaiming the VOLUME-FIRST cluster (0) must succeed");
    B10CHK(fail, res.footprint_registered == 1u && res.released_clusters == 4u &&
                 res.state_written == 1u,
           "G70-11 (1) cluster 0 released: footprint registered + 4 clusters freed");
    B10CHK(fail, res.old_lba == (uint64_t)0u,
           "G70-11 (1) the footprint records old_lba == 0 (the real cluster number)");
    B10CHK(fail, stfs_defrag_footprint_at(0u, &fp) == STFS_BLK_OK &&
                 fp.old_lba == (uint64_t)0u && fp.new_lba == STFS_CLUSTER_NONE,
           "G70-11 (1) reclaim footprint: old_lba=0 (real) + new_lba=sentinel (no new block)");
    B10CHK(fail, st[0] == STFS_CLUSTER_FREE && st[3] == STFS_CLUSTER_FREE,
           "G70-11 (1) cluster 0..3 really went FREE (not silently skipped)");
    recycle_new_lba = fp.new_lba;

    b10_reset();
    init_states(st_mv, B10R_STATES);
    mk_defrag(&dq, STFS_VOLUME_DATA, 9u, 0u, st_mv, B10R_STATES, 0u, 0u, 0u, 0u);
    mk_wiring(&dw, probe_target);
    mk_fp_wiring(&fw, b10_sink);
    B10CHK(fail, stfs_defrag_block_footprinted(&dq, &dw, &fw, &dres) == STFS_BLK_OK,
           "G70-11 (2) a move whose NEW block is cluster 0 must be representable");
    B10CHK(fail, stfs_defrag_footprint_at(0u, &fp) == STFS_BLK_OK &&
                 fp.old_lba == 9u && fp.new_lba == (uint64_t)0u,
           "G70-11 (2) move footprint: new_lba == 0 is a REAL cluster, not the sentinel");
    move_new_lba = fp.new_lba;

    B10CHK(fail, recycle_new_lba != move_new_lba,
           "G70-11 (3) 'no new block' and 'moved to cluster 0' MUST be distinguishable");

    init_states(st, B10R_STATES);
    mk_free(&rq, st, B10R_STATES, 0u, 0u, 0x77u, 0u);
    B10CHK(fail, stfs_free_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
           "G70-11 (4) clusters == 0 still BADARG (the free-0-clusters guard is untouched)");

    if (!fail) printf("G70-11 PASS (cluster 0 reclaimable; sentinel all-ones and distinct from cluster 0)\n");
    else       g_fails++, printf("G70-11 FAIL\n");
}

/* ══════════════════════════════════════════════════════════════════════
 * 裁定 2026-11-12 §1 · **整块蒸发**（文件夹整树回收）的留痕通道
 *
 * 原文：「把每个文件夹和里头的所有文件都视为统一的一个文件『蒸发』掉」。
 *
 * 判据方向（裁定原话：**正向面必须有**）：
 *   · 正向面：正常蒸发 ⇒ 脚印**齐全**（区间完整、逐段可读回）**且可重放**；
 *   · 负对照：绕过入口直接把簇写成 FREE（"无痕蒸发"）⇒ 蒸发后 `alloc_walk`
 *     同样看不到这批簇，**但区间读不回来** ⇒ 判据必须红。
 *
 * 这里最要紧的一条：`alloc_walk 看不到` 这一面**在好坏两种实现上都是真的**
 * （蒸发生效了，簇当然不在"已用"里）。所以它**不能单独当判据** —— 真正的判据是
 * `evap_range_readback()`：能不能顺着 seq 区间把这批簇的**去向**逐段读回来。
 * 正向面要求它 == 1，无痕蒸发要求它 == 0；两面都断言，判据才有牙。
 * ══════════════════════════════════════════════════════════════════════ */
#define EVAP_STATES 12u

/**
 * **恢复侧的动作**：按 `[first..last]` 这个 seq 区间把整批脚印读回来，逐段核
 * `{old_lba, clusters, new_lba}`（有身份再核 `file_id`）。
 * 区间长度不对、序号不连续、任一段对不上 ⇒ 这批簇的"去向"不可知。
 */
static int evap_range_readback(uint64_t first, uint64_t last, uint64_t file_id,
                               const stfs_evaporate_extent_t *ex, uint32_t n) {
    uint64_t k;
    uint64_t i;
    uint64_t cnt = 0u;

    if (last < first) return 0;
    if ((last - first + 1u) != (uint64_t)n) return 0;
    if (stfs_defrag_footprint_count(&cnt) != STFS_BLK_OK) return 0;
    for (k = 0u; k < (uint64_t)n; ++k) {
        stfs_defrag_footprint_t got;
        int found = 0;

        for (i = 0u; i < cnt; ++i) {
            if (stfs_defrag_footprint_at(i, &got) != STFS_BLK_OK) continue;
            if (got.seq == first + k) {
                found = 1;
                break;
            }
        }
        if (!found) return 0;
        if (got.old_lba != ex[k].cluster) return 0;
        if (got.clusters != (uint32_t)ex[k].clusters) return 0;
        if (got.new_lba != STFS_CLUSTER_NONE) return 0;
        if ((file_id != 0u) && (got.file_id != file_id)) return 0;
    }
    return 1;
}

static void mk_evap(stfs_evaporate_request_t *r, stfs_cluster_state_t *st, uint64_t n,
                    uint64_t file_id, const stfs_evaporate_extent_t *ex, uint32_t cnt,
                    uint8_t preempt) {
    int i;

    r->states = st;
    r->state_count = n;
    r->file_id = file_id;
    r->extents = ex;
    r->extent_count = cnt;
    r->preempt = preempt;
    for (i = 0; i < 7; ++i) r->pad[i] = 0u;
}

static void evap_ext(stfs_evaporate_extent_t *e, uint64_t cluster, uint64_t clusters) {
    e->cluster = cluster;
    e->clusters = clusters;
}

static void test_evaporate_footprint(void) {
    int fail = 0;
    stfs_cluster_state_t st[EVAP_STATES];
    stfs_cluster_state_t st2[EVAP_STATES];
    stfs_cooling_gate_t g;
    stfs_defrag_footprint_wiring_t fw;
    stfs_evaporate_request_t rq;
    stfs_evaporate_result_t res;
    stfs_evaporate_extent_t ex[3];
    stfs_evaporate_extent_t ov[2];
    stfs_evaporate_extent_t one[1];
    uint64_t cnt = 0u;
    uint64_t tot = 0u;
    uint64_t k = 0u;
    uint32_t i;

    /* ── 锚点：新码不与旧码撞号；段上限就是脚印环槽数 ─────────────────── */
    B10CHK(fail, (int)STFS_BLK_ERR_FP_FULL == 18 && (int)STFS_BLK_ERR_NO_FOOTPRINT == 17,
           "EVAP anchor: FP_FULL is 18, NO_FOOTPRINT stays 17 (nothing renumbered)");
    B10CHK(fail, (uint32_t)STFS_EVAPORATE_EXTENT_MAX == (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS,
           "EVAP anchor: at most one extent per ring slot (batch must fit the ring)");

    /* ── 正向面：正常蒸发 ⇒ 脚印齐全 + 可重放 + 去向可知 ────────────────── */
    b10_reset();
    init_states(st, EVAP_STATES);
    evap_ext(&ex[0], 0u, 2u);      /* 簇号 0 是**合法**簇号，必须能蒸发 */
    evap_ext(&ex[1], 3u, 1u);
    evap_ext(&ex[2], 5u, 3u);
    mk_evap(&rq, st, EVAP_STATES, 0xE0E0u, ex, 3u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);      /* 冷透了 */
    b10_state_seen(st, EVAP_STATES);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_OK,
           "EVAP (+) evaporating a 3-extent subtree is OK");
    B10CHK(fail, res.footprint_registered == 1u && res.footprint_range_complete == 1u &&
                 res.extents_registered == 3u,
           "EVAP (+) whole batch registered and the seq range is complete");
    B10CHK(fail, res.footprint_first_seq == 1u && res.footprint_last_seq == 3u,
           "EVAP (+) one evaporation = one contiguous seq range [1..3]");
    B10CHK(fail, res.clusters_total == 6u && res.released_clusters == 6u &&
                 res.delayed_clusters == 0u && res.state_written == 1u,
           "EVAP (+) cooled => all 6 clusters released, nothing delayed");
    B10CHK(fail, res.footprint_sink_calls == 3u && g_sink_calls == 3u,
           "EVAP (+) the landing face was called once per extent (3 calls)");
    B10CHK(fail, count_used(st, EVAP_STATES) == EVAP_STATES - 6u,
           "EVAP (+) alloc_walk no longer sees the evaporated clusters (they are FREE)");
    B10CHK(fail, st[0] == STFS_CLUSTER_FREE && st[1] == STFS_CLUSTER_FREE &&
                 st[3] == STFS_CLUSTER_FREE && st[5] == STFS_CLUSTER_FREE &&
                 st[7] == STFS_CLUSTER_FREE,
           "EVAP (+) every cluster of every extent really went FREE");
    B10CHK(fail, st[2] == STFS_CLUSTER_USED && st[4] == STFS_CLUSTER_USED &&
                 st[8] == STFS_CLUSTER_USED,
           "EVAP (+) clusters outside the extents were not touched (no collateral free)");
    B10CHK(fail, evap_range_readback(res.footprint_first_seq, res.footprint_last_seq,
                                     0xE0E0u, ex, 3u) == 1,
           "EVAP (+) the seq range answers WHERE the batch went (per-extent readback)");
    /* 可重放：落地面收到的 3 条 == 内存环里那 3 条（逐字段） */
    for (k = 0u; k < 3u; ++k) {
        stfs_defrag_footprint_t got;
        int found = 0;

        for (i = 0u; i < EVAP_STATES; ++i) {
            if (stfs_defrag_footprint_at((uint64_t)i, &got) != STFS_BLK_OK) continue;
            if (got.seq == 1u + k) {
                found = 1;
                break;
            }
        }
        B10CHK(fail, found == 1, "EVAP (+) replay: ring entry for each seq exists");
        if (found == 0) continue;
        B10CHK(fail, g_sink_fp[k].seq == got.seq && g_sink_fp[k].old_lba == got.old_lba &&
                     g_sink_fp[k].new_lba == got.new_lba &&
                     g_sink_fp[k].file_id == got.file_id &&
                     g_sink_fp[k].clusters == got.clusters &&
                     g_sink_fp[k].kind == got.kind,
               "EVAP (+) replay: what the landing face got is what the ring holds");
        B10CHK(fail, g_sink_fp[k].old_lba == ex[k].cluster &&
                     g_sink_fp[k].clusters == (uint32_t)ex[k].clusters &&
                     g_sink_fp[k].new_lba == STFS_CLUSTER_NONE &&
                     g_sink_fp[k].kind == (uint32_t)STFS_FP_KIND_RELEASE,
               "EVAP (+) replay: per-extent old block, no new block, RELEASE");
    }
    B10CHK(fail, g_sink_used_at[0] == EVAP_STATES && g_sink_used_at[1] == EVAP_STATES &&
                 g_sink_used_at[2] == EVAP_STATES,
           "EVAP (+) registration happened BEFORE any state write (all 3 calls saw USED)");

    /* ── 负对照 A：绕过入口直接写 FREE（无痕蒸发）⇒ 去向不可知 ────────── */
    b10_reset();
    init_states(st2, EVAP_STATES);
    st2[0] = STFS_CLUSTER_FREE;
    st2[1] = STFS_CLUSTER_FREE;
    st2[3] = STFS_CLUSTER_FREE;
    st2[5] = STFS_CLUSTER_FREE;
    st2[6] = STFS_CLUSTER_FREE;
    st2[7] = STFS_CLUSTER_FREE;
    B10CHK(fail, count_used(st2, EVAP_STATES) == EVAP_STATES - 6u,
           "EVAP (-A) a footprint-less evaporation ALSO makes alloc_walk lose the clusters "
           "(so that observation alone cannot be the criterion)");
    B10CHK(fail, stfs_defrag_footprint_count(&cnt) == STFS_BLK_OK && cnt == 0u,
           "EVAP (-A) no footprint was left at all");
    B10CHK(fail, evap_range_readback(1u, 3u, 0xE0E0u, ex, 3u) == 0,
           "EVAP (-A) the seq range cannot answer WHERE the batch went => criterion goes RED");

    /* ── 负对照 B：未接线 ⇒ NOT_WIRED，一个簇都不动 ───────────────────── */
    b10_reset();
    init_states(st2, EVAP_STATES);
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E0u, ex, 3u, 0u);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, 0, &g, &res) == STFS_BLK_ERR_NOT_WIRED &&
                 res.footprint_unwired == 1u && res.footprint_registered == 0u,
           "EVAP (-B) no landing face => NOT_WIRED and no footprint");
    B10CHK(fail, count_used(st2, EVAP_STATES) == EVAP_STATES,
           "EVAP (-B) no landing face => not a single cluster moved");
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, 0, &res) == STFS_BLK_ERR_NOT_WIRED &&
                 res.cooling_unwired == 1u,
           "EVAP (-B) no cooling gate => NOT_WIRED, flagged as the cooling face");

    /* ── 负对照 C：第 2 段落地面拒绝 ⇒ 整批作废、环回滚、一个簇都不动 ──── */
    b10_reset();
    init_states(st2, EVAP_STATES);
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E0u, ex, 3u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    g_sink_fail_at_call = 2u;
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_SINK &&
                 res.footprint_failed == 1u && res.footprint_registered == 0u &&
                 res.extents_registered == 0u && res.footprint_range_complete == 0u,
           "EVAP (-C) landing face rejects the 2nd extent => batch void, range incomplete");
    B10CHK(fail, res.footprint_sink_calls == 2u && g_sink_calls == 2u,
           "EVAP (-C) two calls reached the landing face before the failure");
    B10CHK(fail, count_used(st2, EVAP_STATES) == EVAP_STATES,
           "EVAP (-C) a half-evaporated subtree is forbidden: every cluster is still USED");
    B10CHK(fail, stfs_defrag_footprint_count(&cnt) == STFS_BLK_OK && cnt == 0u &&
                 stfs_defrag_footprint_total(&tot) == STFS_BLK_OK && tot == 0u,
           "EVAP (-C) the memory ring rolled back to its pre-call state (no half history)");
    /* 回滚是否无损：下一次成功登记的序号必须仍从 1 开始 */
    b10_reset();
    init_states(st2, EVAP_STATES);
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E1u, ex, 3u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_OK &&
                 res.footprint_first_seq == 1u,
           "EVAP (-C) rollback was lossless: the next batch starts at seq 1 again");

    /* ── 负对照 D：段间重叠 ⇒ OVERLAP，一个簇都不动 ───────────────────── */
    b10_reset();
    init_states(st2, EVAP_STATES);
    evap_ext(&ov[0], 3u, 2u);
    evap_ext(&ov[1], 4u, 1u);
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E0u, ov, 2u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_OVERLAP,
           "EVAP (-D) overlapping extents => OVERLAP (same clusters released twice)");
    B10CHK(fail, count_used(st2, EVAP_STATES) == EVAP_STATES &&
                 stfs_defrag_footprint_count(&cnt) == STFS_BLK_OK && cnt == 0u,
           "EVAP (-D) nothing moved and nothing was recorded");

    /* ── 负对照 E：段里出现空闲簇 ⇒ STATE（放走别人的块） ─────────────── */
    b10_reset();
    init_states(st2, EVAP_STATES);
    st2[6] = STFS_CLUSTER_FREE;
    evap_ext(&one[0], 5u, 3u);      /* 5,6,7 —— 6 已经是空闲 */
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E0u, one, 1u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_STATE,
           "EVAP (-E) an already-free cluster inside the extent => STATE");
    B10CHK(fail, count_used(st2, EVAP_STATES) == EVAP_STATES - 1u &&
                 stfs_defrag_footprint_count(&cnt) == STFS_BLK_OK && cnt == 0u,
           "EVAP (-E) nothing moved (the free cluster stays free, the rest stay USED)");

    /* ── 负对照 F：环装不下整批 ⇒ FP_FULL，一个簇都不动 ───────────────── */
    b10_reset();
    init_states(st2, EVAP_STATES);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    for (i = 0u; i < (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS; ++i) {
        stfs_free_footprint_request_t fr;
        stfs_free_footprint_result_t fres;

        fr.states = 0;              /* 只登记脚印、不写状态表（填环用，簇号超出 12 也无所谓） */
        fr.state_count = 0u;
        fr.cluster = (uint64_t)i;
        fr.clusters = 1u;
        fr.file_id = 0x5000u + (uint64_t)i;
        fr.preempt = 0u;
        for (k = 0u; k < 7u; ++k) fr.pad[k] = 0u;
        (void)stfs_free_footprinted(&fr, &fw, &g, &fres);
    }
    B10CHK(fail, stfs_defrag_footprint_count(&cnt) == STFS_BLK_OK &&
                 cnt == (uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS,
           "EVAP (-F) ring is full before the batch");
    init_states(st2, EVAP_STATES);
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E0u, ex, 3u, 0u);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_FP_FULL,
           "EVAP (-F) a batch that does not fit the ring => FP_FULL (never a half history)");
    B10CHK(fail, count_used(st2, EVAP_STATES) == EVAP_STATES,
           "EVAP (-F) ring full => not a single cluster moved");

    /* ── 负对照 G：没冷透 + 压力取舍 ⇒ 放行但**照样留痕**（kind = PREEMPT）── */
    b10_reset();
    init_states(st2, EVAP_STATES);
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E2u, ex, 3u, 1u);
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 0u, 10000u, 100u, 500u, 1u);          /* 没冷透 */
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_OK &&
                 res.preempted == 1u && res.kind == (uint32_t)STFS_FP_KIND_PREEMPT &&
                 res.footprint_registered == 1u && res.released_clusters == 6u,
           "EVAP (-G) preemption is allowed, the footprint is NOT waived (kind = PREEMPT)");
    B10CHK(fail, evap_range_readback(res.footprint_first_seq, res.footprint_last_seq,
                                     0xE0E2u, ex, 3u) == 1,
           "EVAP (-G) a preempted batch is still fully traceable");

    /* ── 入参纪律 ───────────────────────────────────────────────────── */
    b10_reset();
    init_states(st2, EVAP_STATES);
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E0u, 0, 3u, 0u);
    mk_fp_wiring(&fw, b10_sink);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
           "EVAP args: extents == NULL => BADARG");
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E0u, ex, 0u, 0u);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
           "EVAP args: extent_count == 0 => BADARG");
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E0u, ex,
            (uint32_t)STFS_EVAPORATE_EXTENT_MAX + 1u, 0u);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
           "EVAP args: more extents than ring slots => BADARG (cannot ever fit)");
    evap_ext(&one[0], 5u, 0u);
    mk_evap(&rq, st2, EVAP_STATES, 0xE0E0u, one, 1u, 0u);
    B10CHK(fail, stfs_evaporate_footprinted(&rq, &fw, &g, &res) == STFS_BLK_ERR_BADARG,
           "EVAP args: an extent with 0 clusters => BADARG");
    B10CHK(fail, stfs_evaporate_footprinted(0, &fw, &g, &res) == STFS_BLK_ERR_BADARG &&
                 stfs_evaporate_footprinted(&rq, &fw, &g, 0) == STFS_BLK_ERR_BADARG,
           "EVAP args: NULL request / NULL result => BADARG");

    if (!fail) printf("EVAP PASS (evaporate: complete seq range, per-extent readback, "
                      "batch rollback; footprint-less evaporation goes RED)\n");
    else       g_fails++, printf("EVAP FAIL\n");
}

/* ══════════════════════════════════════════════════════════════════════
 * B10-P3 · 脚印退化（四级）：完整性不可牺牲，牺牲时间与规模
 *
 * 判据全在**行为**上，不看自述：
 *   · level=0 ⇒ 一条不动，环与淘汰前**逐字节**相同（今天的行为）；
 *   · level=1/2/3 ⇒ 条数下降；留下的每条 `complete() == 1` 且与淘汰前快照
 *     **memcmp 逐字节相同**（整条留，不是"字段看着对"）；被淘汰的序号在环里
 *     **一条都不剩**（整条丢，不是截断）；
 *   · ④ 的保留集合 ⊆ ③ 的保留集合；降级（3 → 1）不再删任何一条；
 *   · `evict()` **不调落地面**（持久面不归本包管）。
 * ══════════════════════════════════════════════════════════════════════ */

#define FP_DEG_MAX 16u

typedef struct fp_deg_snap {
    stfs_defrag_footprint_t rec[FP_DEG_MAX];
    uint64_t n;
} fp_deg_snap_t;

/* 造一条脚印：走**回收面**（states == NULL ⇒ 只登记脚印、不写状态表），
 * 冷透的闸门 ⇒ kind = RELEASE（归还面：new_lba == STFS_CLUSTER_NONE）。 */
static void fp_deg_add(uint64_t file_id, uint64_t cluster) {
    stfs_free_footprint_request_t fr;
    stfs_free_footprint_result_t fres;
    stfs_defrag_footprint_wiring_t fw;
    stfs_cooling_gate_t g;
    int i;
    mk_fp_wiring(&fw, b10_sink);
    mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);
    fr.states = 0;
    fr.state_count = 0u;
    fr.cluster = cluster;
    fr.clusters = 1u;
    fr.file_id = file_id;
    fr.preempt = 0u;
    for (i = 0; i < 7; ++i) fr.pad[i] = 0u;
    (void)stfs_free_footprinted(&fr, &fw, &g, &fres);
}

static void fp_deg_take(fp_deg_snap_t *s) {
    uint64_t n = 0u;
    uint64_t i;
    s->n = 0u;
    if (stfs_defrag_footprint_count(&n) != STFS_BLK_OK) return;
    if (n > (uint64_t)FP_DEG_MAX) n = (uint64_t)FP_DEG_MAX;
    for (i = 0u; i < n; ++i) {
        if (stfs_defrag_footprint_at(i, &s->rec[i]) != STFS_BLK_OK) { s->n = i; return; }
    }
    s->n = n;
}

static int fp_deg_find(const fp_deg_snap_t *s, uint64_t seq,
                       stfs_defrag_footprint_t *out) {
    uint64_t i;
    for (i = 0u; i < s->n; ++i) {
        if (s->rec[i].seq == seq) {
            if (out != 0) *out = s->rec[i];
            return 1;
        }
    }
    return 0;
}

static int fp_deg_ring_has(uint64_t seq, stfs_defrag_footprint_t *out) {
    uint64_t n = 0u;
    uint64_t i;
    if (stfs_defrag_footprint_count(&n) != STFS_BLK_OK) return 0;
    for (i = 0u; i < n; ++i) {
        stfs_defrag_footprint_t cur;
        if (stfs_defrag_footprint_at(i, &cur) != STFS_BLK_OK) return 0;
        if (cur.seq == seq) {
            if (out != 0) *out = cur;
            return 1;
        }
    }
    return 0;
}

/* 环与快照**逐字节**相同（level=0 的等价证据）。 */
static int fp_deg_same(const fp_deg_snap_t *s) {
    uint64_t n = 0u;
    uint64_t i;
    if (stfs_defrag_footprint_count(&n) != STFS_BLK_OK) return 0;
    if (n != s->n) return 0;
    for (i = 0u; i < n; ++i) {
        stfs_defrag_footprint_t cur;
        if (stfs_defrag_footprint_at(i, &cur) != STFS_BLK_OK) return 0;
        if (memcmp(&s->rec[i], &cur, sizeof(cur)) != 0) return 0;
    }
    return 1;
}

/* 留下的每条：结构自洽 ＋ 与淘汰前快照逐字节相同（整条留）。 */
static int fp_deg_survivors_whole(const fp_deg_snap_t *before, uint32_t *out_n) {
    uint64_t n = 0u;
    uint64_t i;
    if (stfs_defrag_footprint_count(&n) != STFS_BLK_OK) return 0;
    for (i = 0u; i < n; ++i) {
        stfs_defrag_footprint_t cur;
        stfs_defrag_footprint_t old;
        uint8_t ok = 0u;
        if (stfs_defrag_footprint_at(i, &cur) != STFS_BLK_OK) return 0;
        if (stfs_defrag_footprint_complete(&cur, &ok) != STFS_BLK_OK || ok != 1u) return 0;
        if (fp_deg_find(before, cur.seq, &old) == 0) return 0;   /* 不许凭空出现 */
        if (memcmp(&old, &cur, sizeof(cur)) != 0) return 0;      /* 整条，不是半条 */
    }
    if (out_n != 0) *out_n = (uint32_t)n;
    return 1;
}

/* 被淘汰的**整条**消失：快照里有、现在没有的条数（应与 evicted 相等）。 */
static int fp_deg_dropped_gone(const fp_deg_snap_t *before, uint32_t *out_dropped) {
    uint64_t i;
    uint32_t dropped = 0u;
    for (i = 0u; i < before->n; ++i) {
        if (fp_deg_ring_has(before->rec[i].seq, 0) == 0) dropped += 1u;
    }
    if (out_dropped != 0) *out_dropped = dropped;
    return 1;
}

static void test_fp_degrade(void) {
    int fail = 0;
    fp_deg_snap_t before;
    stfs_defrag_footprint_t got;
    stfs_defrag_footprint_meta_t meta;
    uint64_t ev = 0u;
    uint64_t n = 0u;
    uint64_t tot = 0u;
    uint64_t dr = 0u;
    uint32_t lv = 0u;
    uint32_t gen = 0u;
    uint32_t cnt = 0u;
    uint64_t i;

    /* ── 锚点：新 API 的形状；40 B 的脚印记录**一个字节都没动** ───────── */
    B10CHK(fail, (uint64_t)sizeof(stfs_defrag_footprint_t) == 40u,
           "P3 the 40-byte footprint record is untouched (no tail fields)");
    B10CHK(fail, (uint64_t)sizeof(stfs_defrag_footprint_meta_t) == 32u,
           "P3 the degradation readout is a separate 32-byte struct");
    B10CHK(fail, (uint64_t)STFS_DEFRAG_FOOTPRINT_KEEP_NEW == 4u &&
           (uint64_t)STFS_DEFRAG_FOOTPRINT_HOT_WINDOW == 8u,
           "P3 retention constants are the documented ones (4 / 8)");
    B10CHK(fail, (int)STFS_FP_LEVEL_NORMAL == 0 && (int)STFS_FP_LEVEL_RECENT == 1 &&
           (int)STFS_FP_LEVEL_ONE_STEP == 2 && (int)STFS_FP_LEVEL_HOT_ONLY == 3 &&
           (uint32_t)STFS_FP_LEVEL_MAX == 3u,
           "P3 levels are 0..3 (0 = today's behaviour)");

    /* ── 入参纪律 ───────────────────────────────────────────────────── */
    b10_reset();
    B10CHK(fail, stfs_defrag_footprint_evict(0u, 0) == STFS_BLK_ERR_BADARG,
           "P3 evict(NULL) is BADARG");
    B10CHK(fail, stfs_defrag_footprint_evict(4u, &ev) == STFS_BLK_ERR_BADARG,
           "P3 evict(4) is BADARG (no invented higher level)");
    B10CHK(fail, stfs_defrag_footprint_level(0) == STFS_BLK_ERR_BADARG &&
           stfs_defrag_footprint_dropped(0) == STFS_BLK_ERR_BADARG &&
           stfs_defrag_footprint_generation(0) == STFS_BLK_ERR_BADARG,
           "P3 every readout rejects a null out pointer");
    B10CHK(fail, stfs_defrag_footprint_meta_at(0u, 0) == STFS_BLK_ERR_BADARG &&
           stfs_defrag_footprint_meta_at(0u, &meta) == STFS_BLK_ERR_NO_FOOTPRINT,
           "P3 meta_at on an empty ring is NO_FOOTPRINT (no empty-entry hit)");
    {
        uint8_t okc = 0u;
        B10CHK(fail, stfs_defrag_footprint_complete(0, &okc) == STFS_BLK_ERR_BADARG,
               "P3 complete(NULL fp) is BADARG");
    }

    /* ── complete() 有牙：每一条"不算完整"的分支都单独验 ───────────── */
    {
        stfs_defrag_footprint_t t;
        uint8_t ok = 1u;
        t.seq = 0u; t.old_lba = 0u; t.new_lba = 1u; t.file_id = 0u;
        t.kind = 0u; t.clusters = 1u;
        B10CHK(fail, stfs_defrag_footprint_complete(&t, &ok) == STFS_BLK_OK && ok == 0u,
               "P3 complete: seq == 0 is not a whole record");
        t.seq = 1u; t.clusters = 0u;
        B10CHK(fail, stfs_defrag_footprint_complete(&t, &ok) == STFS_BLK_OK && ok == 0u,
               "P3 complete: clusters == 0 is not a whole record");
        t.clusters = 1u; t.old_lba = STFS_CLUSTER_NONE;
        B10CHK(fail, stfs_defrag_footprint_complete(&t, &ok) == STFS_BLK_OK && ok == 0u,
               "P3 complete: old_lba == NONE is not a real block");
        t.old_lba = 5u; t.new_lba = STFS_CLUSTER_NONE;
        B10CHK(fail, stfs_defrag_footprint_complete(&t, &ok) == STFS_BLK_OK && ok == 0u,
               "P3 complete: a move without a new block is not whole");
        t.new_lba = 6u;
        B10CHK(fail, stfs_defrag_footprint_complete(&t, &ok) == STFS_BLK_OK && ok == 1u,
               "P3 complete: a full move record is whole");
        t.kind = (uint32_t)STFS_FP_KIND_RELEASE;
        B10CHK(fail, stfs_defrag_footprint_complete(&t, &ok) == STFS_BLK_OK && ok == 0u,
               "P3 complete: a release with a new block is not whole");
        t.new_lba = STFS_CLUSTER_NONE;
        B10CHK(fail, stfs_defrag_footprint_complete(&t, &ok) == STFS_BLK_OK && ok == 1u,
               "P3 complete: a full release record is whole");
        t.kind = 7u;
        B10CHK(fail, stfs_defrag_footprint_complete(&t, &ok) == STFS_BLK_OK && ok == 0u,
               "P3 complete: an unknown kind is not whole");
        B10CHK(fail, stfs_defrag_footprint_complete(&t, 0) == STFS_BLK_ERR_BADARG,
               "P3 complete(NULL ok) is BADARG");
    }

    /* ── ① level = 0：与今天**逐字节**等价 ─────────────────────────── */
    b10_reset();
    for (i = 0u; i < 12u; ++i) fp_deg_add(1000u + i, 10u + i);
    fp_deg_take(&before);
    B10CHK(fail, before.n == 12u, "P3 setup: 12 footprints registered");
    ev = 99u;
    B10CHK(fail, stfs_defrag_footprint_evict(0u, &ev) == STFS_BLK_OK && ev == 0u,
           "P3 level 0 evicts nothing");
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 12u &&
           stfs_defrag_footprint_total(&tot) == STFS_BLK_OK && tot == 12u &&
           stfs_defrag_footprint_dropped(&dr) == STFS_BLK_OK && dr == 0u,
           "P3 level 0: count / total / dropped all unchanged");
    B10CHK(fail, stfs_defrag_footprint_level(&lv) == STFS_BLK_OK && lv == 0u,
           "P3 level 0 reports level 0");
    B10CHK(fail, fp_deg_same(&before) == 1,
           "P3 level 0: the ring is byte-identical to today (entry by entry)");
    B10CHK(fail, stfs_defrag_footprint_meta_at(0u, &meta) == STFS_BLK_OK &&
           meta.generation == 0u,
           "P3 level 0: every entry is generation 0 (nothing was ever degraded)");
    b10_reset();
    ev = 99u;
    B10CHK(fail, stfs_defrag_footprint_evict(0u, &ev) == STFS_BLK_OK && ev == 0u &&
           stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 0u,
           "P3 level 0 on an empty ring is a clean no-op");

    /* ── ② level = 1：只留新脚印（最旧的整条丢） ───────────────────── */
    b10_reset();
    for (i = 0u; i < 12u; ++i) fp_deg_add(2000u + i, 20u + i);
    fp_deg_take(&before);
    {
        uint64_t calls_before = g_sink_calls;
        ev = 0u;
        B10CHK(fail, stfs_defrag_footprint_evict(1u, &ev) == STFS_BLK_OK && ev == 8u,
               "P3 level 1 drops the 8 oldest of 12 (keeps KEEP_NEW = 4)");
        B10CHK(fail, g_sink_calls == calls_before,
               "P3 eviction never calls the persistent sink (memory face only)");
    }
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 4u,
           "P3 level 1 leaves 4 entries");
    B10CHK(fail, fp_deg_survivors_whole(&before, &cnt) == 1 && cnt == 4u,
           "P3 level 1: every survivor is whole (complete() + byte-identical to before)");
    {
        uint32_t gone = 0u;
        B10CHK(fail, fp_deg_dropped_gone(&before, &gone) == 1 && gone == 8u,
               "P3 level 1: the 8 dropped entries are gone as whole records (none truncated)");
    }
    B10CHK(fail, stfs_defrag_footprint_at(0u, &got) == STFS_BLK_OK && got.seq == 9u &&
           stfs_defrag_footprint_at(3u, &got) == STFS_BLK_OK && got.seq == 12u,
           "P3 level 1 keeps exactly the newest four, oldest-first order intact");
    B10CHK(fail, stfs_defrag_footprint_total(&tot) == STFS_BLK_OK && tot == 12u &&
           stfs_defrag_footprint_dropped(&dr) == STFS_BLK_OK && dr == 8u,
           "P3 level 1: cumulative total still 12, dropped = 8");
    B10CHK(fail, stfs_defrag_footprint_level(&lv) == STFS_BLK_OK && lv == 1u,
           "P3 the level readout follows the applied level");
    B10CHK(fail, stfs_defrag_footprint_generation(&gen) == STFS_BLK_OK && gen >= 1u,
           "P3 generation advanced when history was cut");
    ev = 99u;
    B10CHK(fail, stfs_defrag_footprint_evict(1u, &ev) == STFS_BLK_OK && ev == 0u &&
           stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 4u,
           "P3 level 1 is idempotent (a second call drops nothing)");

    /* ── ③ level = 2：只留一步（每个身份只留最近一条） ─────────────── */
    b10_reset();
    for (i = 0u; i < 16u; ++i) fp_deg_add(3000u + (i % 4u), 30u + i);
    fp_deg_take(&before);
    B10CHK(fail, before.n == 16u, "P3 setup: 4 objects x 4 steps = 16 footprints");
    ev = 0u;
    B10CHK(fail, stfs_defrag_footprint_evict(2u, &ev) == STFS_BLK_OK && ev == 12u,
           "P3 level 2 keeps one step per object (16 -> 4)");
    B10CHK(fail, fp_deg_survivors_whole(&before, &cnt) == 1 && cnt == 4u,
           "P3 level 2: every survivor is whole and byte-identical to before");
    B10CHK(fail, stfs_defrag_footprint_latest_for(3000u, &got) == STFS_BLK_OK && got.seq == 13u &&
           stfs_defrag_footprint_latest_for(3001u, &got) == STFS_BLK_OK && got.seq == 14u &&
           stfs_defrag_footprint_latest_for(3002u, &got) == STFS_BLK_OK && got.seq == 15u &&
           stfs_defrag_footprint_latest_for(3003u, &got) == STFS_BLK_OK && got.seq == 16u,
           "P3 level 2 keeps each object's latest step (13..16)");
    B10CHK(fail, stfs_defrag_footprint_meta_at(0u, &meta) == STFS_BLK_OK && meta.moves == 1u,
           "P3 level 2 leaves exactly one entry per object");

    /* ── ④ level = 3：冷数据不留脚印（热数据仍留一条） ─────────────── */
    b10_reset();
    fp_deg_add(4001u, 40u);   /* seq 1：冷（只搬过一次，且在窗口之外） */
    fp_deg_add(4002u, 41u);   /* seq 2：冷 */
    for (i = 0u; i < 14u; ++i) fp_deg_add(4003u, 42u + i);   /* seq 3..16：热（14 步） */
    fp_deg_take(&before);
    B10CHK(fail, before.n == 16u, "P3 setup: 2 cold objects + 1 hot object (14 steps)");
    B10CHK(fail, stfs_defrag_footprint_meta_at(0u, &meta) == STFS_BLK_OK &&
           meta.seq == 1u && meta.moves == 1u &&
           meta.tier == (uint32_t)STFS_FP_TIER_COLD,
           "P3 meta: a single old move is COLD (tier is observable, not inferred)");
    B10CHK(fail, stfs_defrag_footprint_meta_at(15u, &meta) == STFS_BLK_OK &&
           meta.seq == 16u && meta.moves == 14u &&
           meta.tier == (uint32_t)STFS_FP_TIER_HOT,
           "P3 meta: a repeatedly moved object is HOT");
    ev = 0u;
    B10CHK(fail, stfs_defrag_footprint_evict(3u, &ev) == STFS_BLK_OK && ev == 15u,
           "P3 level 3 drops cold history and chain bodies (16 -> 1)");
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 1u,
           "P3 level 3 leaves exactly one entry");
    B10CHK(fail, fp_deg_survivors_whole(&before, &cnt) == 1 && cnt == 1u,
           "P3 level 3: the survivor is whole and byte-identical to before");
    B10CHK(fail, stfs_defrag_footprint_latest_for(4001u, &got) == STFS_BLK_ERR_NO_FOOTPRINT &&
           stfs_defrag_footprint_latest_for(4002u, &got) == STFS_BLK_ERR_NO_FOOTPRINT,
           "P3 level 3: cold objects keep no footprint at all");
    B10CHK(fail, stfs_defrag_footprint_latest_for(4003u, &got) == STFS_BLK_OK &&
           got.seq == 16u,
           "P3 level 3: the hot object still has its latest step");

    /* ── ④ 的保留集合 ⊆ ③（阶梯不许凭空造历史） ───────────────────── */
    {
        fp_deg_snap_t s2;
        fp_deg_snap_t s3;
        uint64_t k;
        int subset = 1;
        b10_reset();
        fp_deg_add(5001u, 50u);
        fp_deg_add(5002u, 51u);
        for (i = 0u; i < 14u; ++i) fp_deg_add(5003u, 52u + i);
        ev = 0u;
        (void)stfs_defrag_footprint_evict(2u, &ev);
        fp_deg_take(&s2);
        b10_reset();
        fp_deg_add(5001u, 50u);
        fp_deg_add(5002u, 51u);
        for (i = 0u; i < 14u; ++i) fp_deg_add(5003u, 52u + i);
        ev = 0u;
        (void)stfs_defrag_footprint_evict(3u, &ev);
        fp_deg_take(&s3);
        for (k = 0u; k < s3.n; ++k) {
            if (fp_deg_find(&s2, s3.rec[k].seq, 0) == 0) subset = 0;
        }
        B10CHK(fail, subset == 1 && s3.n <= s2.n,
               "P3 level 3 retention is a subset of level 2's (never invents history)");
    }

    /* ── 降级不再删：淘汰不可逆，"恢复"不许变成二次破坏 ───────────── */
    b10_reset();
    for (i = 0u; i < 16u; ++i) fp_deg_add(6000u + (i % 2u), 60u + i);
    ev = 0u;
    (void)stfs_defrag_footprint_evict(3u, &ev);
    (void)stfs_defrag_footprint_count(&n);
    {
        uint64_t n_before_relax = n;
        ev = 99u;
        B10CHK(fail, stfs_defrag_footprint_evict(1u, &ev) == STFS_BLK_OK && ev == 0u &&
               stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == n_before_relax,
               "P3 relaxing 3 -> 1 never deletes more (eviction is irreversible)");
        B10CHK(fail, stfs_defrag_footprint_level(&lv) == STFS_BLK_OK && lv == 1u,
               "P3 relaxing only changes the reported mode");
    }

    /* ── 压缩之后环仍然自洽：密排、回绕、按身份查 ───────────────────── */
    b10_reset();
    for (i = 0u; i < 12u; ++i) fp_deg_add(7000u + i, 70u + i);
    ev = 0u;
    (void)stfs_defrag_footprint_evict(1u, &ev);      /* 剩 seq 9..12，密排在 0..3 */
    for (i = 0u; i < 12u; ++i) fp_deg_add(8000u + i, 80u + i);   /* seq 13..24 */
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 16u,
           "P3 after compaction the ring refills to 16");
    B10CHK(fail, stfs_defrag_footprint_at(0u, &got) == STFS_BLK_OK && got.seq == 9u,
           "P3 oldest-first order survives the compaction");
    B10CHK(fail, stfs_defrag_footprint_at(15u, &got) == STFS_BLK_OK && got.seq == 24u,
           "P3 the newest entry is still last");
    fp_deg_add(9000u, 99u);   /* seq 25 ⇒ 覆盖最旧（seq 9） */
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 16u &&
           stfs_defrag_footprint_at(0u, &got) == STFS_BLK_OK && got.seq == 10u &&
           stfs_defrag_footprint_at(15u, &got) == STFS_BLK_OK && got.seq == 25u,
           "P3 after compaction the wrap-around still overwrites the oldest (today's FIFO)");
    B10CHK(fail, stfs_defrag_footprint_latest_for(9000u, &got) == STFS_BLK_OK &&
           got.seq == 25u,
           "P3 identity lookup still works after compaction + wrap");

    /* ── 边角：少于 KEEP_NEW 不丢；身份未知整桶只留最新一条 ─────────── */
    b10_reset();
    fp_deg_add(9500u, 95u);
    fp_deg_add(9501u, 96u);
    ev = 99u;
    B10CHK(fail, stfs_defrag_footprint_evict(1u, &ev) == STFS_BLK_OK && ev == 0u &&
           stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 2u,
           "P3 level 1 keeps everything while the ring holds fewer than KEEP_NEW");
    b10_reset();
    for (i = 0u; i < 6u; ++i) fp_deg_add(0u, 110u + i);   /* 身份未知 */
    ev = 0u;
    B10CHK(fail, stfs_defrag_footprint_evict(2u, &ev) == STFS_BLK_OK && ev == 5u,
           "P3 level 2 treats the unknown-identity bucket as one object (keeps its newest)");
    B10CHK(fail, stfs_defrag_footprint_count(&n) == STFS_BLK_OK && n == 1u &&
           stfs_defrag_footprint_at(0u, &got) == STFS_BLK_OK && got.seq == 6u,
           "P3 the surviving unknown-identity record is the newest one");

    if (!fail) printf("P3 PASS (four-level degradation: whole-record eviction, "
                      "complete survivors, level 0 == today)\n");
    else       g_fails++, printf("P3 FAIL\n");
}

/* ==========================================================================
 * 2026-12-14：公共入参的`struct_size` 闸门改**加性**（>= 下限）—— 70 侧 5 处
 *
 * 处方（与 05 的 STFS_EA_*_MIN_BYTES、40 的 STFS_VOLUME_OPEN_OPTS_MIN_BYTES、
 * 50 的 STFS_JOURNAL_OPT_MIN_BYTES 同一形态）：
 *   下限 = 本层**真的读**的最后一个字段末端（offsetof + sizeof），不是"结构有多大"；
 *   struct_size < 下限 ⇒ 拒（本层连自己要读的字段都不全，一个字节都不解释）；
 *   struct_size >= 下限 ⇒ 收（尾部本层不解释的字段不读；**更长的新头照收**）。
 * 本包 5 处：
 *   · defrag.c:579   stfs_defrag_wiring_t           → offset_probe_cookie 末端（24 == sizeof）
 *   · defrag.c:585   stfs_defrag_footprint_wiring_t → sink_cookie 末端        （24 == sizeof）
 *   · defrag.c:859   同上（stfs_free_footprinted）
 *   · defrag.c:1075  同上（stfs_evaporate_footprinted）
 *   · alloc_state.c  stfs_blk_alloc_options_t       → bad_cookie 末端         （80 == sizeof）
 * 每处三段：① = 下限仍能过，产物与"按本版 sizeof 自述"的基线同值；
 *           ② 下限−4 仍拒（BADARG），且 out 一个字节都没被写（闸门在动状态之前）；
 *           ③ sizeof+8 + 尾部毒饵照收，rc 与基线相同。
 * 诚实边界：5 处的下限都**恰等于** sizeof（末字段就是本层真的读的最后一个字段）
 * ⇒ ① 与今天的正例同值，判别力全在 ③（把闸门改回 != sizeof ⇒ ③ 直接红）。
 * ========================================================================== */
static unsigned g_optsmin_checks = 0u;

#define OPMINCHK(cond, msg) do { g_optsmin_checks++; CHK(fail, (cond), (msg)); } while (0)

unsigned stfs_opts_min_checks(void) { return g_optsmin_checks; }

int stfs_run_opts_min_tests(void)
{
    int fail = 0;

    printf("2026-12-14 70 公共入参的加性尺寸下限（defrag wiring ×1 / footprint wiring ×3 / alloc options）\n");

    /* ── ① stfs_defrag_wiring_t（defrag.c:579，经 defrag_block_footprinted 入口）── */
    {
        stfs_cluster_state_t st[4];
        stfs_defrag_request_t r;
        union {
            stfs_defrag_wiring_t w;
            uint8_t raw[sizeof(stfs_defrag_wiring_t) + 8u];
        } uw;
        stfs_defrag_footprint_wiring_t fw;
        stfs_defrag_result_t res;
        const uint32_t min_b =
            (uint32_t)(offsetof(stfs_defrag_wiring_t, offset_probe_cookie) +
                       sizeof(((stfs_defrag_wiring_t *)0)->offset_probe_cookie));
        stfs_blk_status_t rc_base;

        OPMINCHK(min_b == (uint32_t)sizeof(stfs_defrag_wiring_t),
                 "70 wiring 下限 == sizeof（24）：末字段就是本层读的最后一个字段");
        b10_reset();
        init_states(st, 2u);
        mk_defrag(&r, STFS_VOLUME_DATA, 100u, 200u, st, 2u, 0u, 1u, 1u, 0u);
        r.file_id = 7u;
        mk_wiring(&uw.w, probe_target);
        mk_fp_wiring(&fw, b10_sink);

        memset(&res, 0, sizeof(res));
        rc_base = stfs_defrag_block_footprinted(&r, &uw.w, &fw, &res);
        OPMINCHK(rc_base == STFS_BLK_OK, "70 wiring 基线：本版 sizeof ⇒ OK");
        OPMINCHK(res.footprint_seq == 1u, "70 wiring 基线：脚印 seq = 1");

        /* ① 旧写法（= 下限 == sizeof）⇒ 仍能过，产物同值 */
        b10_reset();
        init_states(st, 2u);
        memset(&res, 0, sizeof(res));
        OPMINCHK(stfs_defrag_block_footprinted(&r, &uw.w, &fw, &res) == rc_base,
                 "70 wiring ① = 下限 ⇒ 仍能过（rc 与基线相同）");
        OPMINCHK(res.footprint_seq == 1u && res.old_block_released == 1u,
                 "70 wiring ① 产物与基线逐值相同（seq / 释放）");

        /* ② 截断（下限-4）+ 边界毒饵 ⇒ BADARG，且 out 一字未写。
         *    判别力：闸门若被绕过，走完状态改动后 rc 会是 OK（不是 BADARG）。 */
        b10_reset();
        init_states(st, 2u);
        uw.w.struct_size = min_b - 4u;
        *(uint32_t *)(void *)(uw.raw + min_b - 4u) = 0xDEADBEEFu;
        memset(&res, 0x5A, sizeof(res));
        OPMINCHK(stfs_defrag_block_footprinted(&r, &uw.w, &fw, &res) == STFS_BLK_ERR_BADARG,
                 "70 wiring ② 截断（下限-4）⇒ 仍拒（BADARG）");
        OPMINCHK(res.footprint_registered == (uint8_t)0x5A,
                 "70 wiring ② out 一个字节都没被写（闸门在 result_clear 之前）");
        OPMINCHK(count_used(st, 2u) == 2u, "70 wiring ② 旧块仍 USED（没有被释放）");
        uw.w.struct_size = min_b;

        /* ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收 */
        b10_reset();
        init_states(st, 2u);
        uw.w.struct_size = (uint32_t)sizeof(stfs_defrag_wiring_t) + 8u;
        *(uint32_t *)(void *)(uw.raw + sizeof(stfs_defrag_wiring_t)) = 0xDEADBEEFu;
        memset(&res, 0, sizeof(res));
        OPMINCHK(stfs_defrag_block_footprinted(&r, &uw.w, &fw, &res) == rc_base,
                 "70 wiring ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红）");
        uw.w.struct_size = min_b;
    }

    /* ── ② stfs_defrag_footprint_wiring_t（defrag.c:585，同入口的第二张表）── */
    {
        stfs_cluster_state_t st[4];
        stfs_defrag_request_t r;
        stfs_defrag_wiring_t w;
        union {
            stfs_defrag_footprint_wiring_t fw;
            uint8_t raw[sizeof(stfs_defrag_footprint_wiring_t) + 8u];
        } ufw;
        stfs_defrag_result_t res;
        const uint32_t min_b =
            (uint32_t)(offsetof(stfs_defrag_footprint_wiring_t, sink_cookie) +
                       sizeof(((stfs_defrag_footprint_wiring_t *)0)->sink_cookie));
        stfs_blk_status_t rc_base;

        OPMINCHK(min_b == (uint32_t)sizeof(stfs_defrag_footprint_wiring_t),
                 "70 fp-wiring 下限 == sizeof（24）");
        b10_reset();
        init_states(st, 2u);
        mk_defrag(&r, STFS_VOLUME_DATA, 100u, 200u, st, 2u, 0u, 1u, 1u, 0u);
        r.file_id = 7u;
        mk_wiring(&w, probe_target);
        mk_fp_wiring(&ufw.fw, b10_sink);

        memset(&res, 0, sizeof(res));
        rc_base = stfs_defrag_block_footprinted(&r, &w, &ufw.fw, &res);
        OPMINCHK(rc_base == STFS_BLK_OK, "70 fp-wiring 基线 ⇒ OK");

        b10_reset();                 /* ① = 下限 */
        init_states(st, 2u);
        memset(&res, 0, sizeof(res));
        OPMINCHK(stfs_defrag_block_footprinted(&r, &w, &ufw.fw, &res) == rc_base,
                 "70 fp-wiring ① = 下限 ⇒ 仍能过");
        OPMINCHK(res.footprint_seq == 1u, "70 fp-wiring ① 产物同值（seq）");

        b10_reset();                 /* ② 截断 + 毒饵 */
        init_states(st, 2u);
        ufw.fw.struct_size = min_b - 4u;
        *(uint32_t *)(void *)(ufw.raw + min_b - 4u) = 0xDEADBEEFu;
        memset(&res, 0x5A, sizeof(res));
        OPMINCHK(stfs_defrag_block_footprinted(&r, &w, &ufw.fw, &res) == STFS_BLK_ERR_BADARG,
                 "70 fp-wiring ② 截断（下限-4）⇒ 仍拒（BADARG）");
        OPMINCHK(res.footprint_registered == (uint8_t)0x5A, "70 fp-wiring ② out 一字未写");
        ufw.fw.struct_size = min_b;

        b10_reset();                 /* ③ 更长 + 毒饵 */
        init_states(st, 2u);
        ufw.fw.struct_size = (uint32_t)sizeof(stfs_defrag_footprint_wiring_t) + 8u;
        *(uint32_t *)(void *)(ufw.raw + sizeof(stfs_defrag_footprint_wiring_t)) = 0xDEADBEEFu;
        memset(&res, 0, sizeof(res));
        OPMINCHK(stfs_defrag_block_footprinted(&r, &w, &ufw.fw, &res) == rc_base,
                 "70 fp-wiring ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红）");
        ufw.fw.struct_size = min_b;
    }

    /* ── ③ stfs_defrag_footprint_wiring_t（defrag.c:859：stfs_free_footprinted）── */
    {
        stfs_cluster_state_t st[B10R_STATES];
        stfs_cooling_gate_t g;
        stfs_free_footprint_request_t rq;
        union {
            stfs_defrag_footprint_wiring_t fw;
            uint8_t raw[sizeof(stfs_defrag_footprint_wiring_t) + 8u];
        } ufw;
        stfs_free_footprint_result_t res;
        const uint32_t min_b =
            (uint32_t)(offsetof(stfs_defrag_footprint_wiring_t, sink_cookie) +
                       sizeof(((stfs_defrag_footprint_wiring_t *)0)->sink_cookie));
        stfs_blk_status_t rc_base;

        b10_reset();
        init_states(st, B10R_STATES);
        mk_free(&rq, st, B10R_STATES, 3u, 2u, 0x1234u, 0u);
        mk_fp_wiring(&ufw.fw, b10_sink);
        mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);   /* 冷透了 */

        memset(&res, 0, sizeof(res));
        rc_base = stfs_free_footprinted(&rq, &ufw.fw, &g, &res);
        OPMINCHK(rc_base == STFS_BLK_OK, "70 free-fp 基线 ⇒ OK");
        OPMINCHK(res.footprint_seq == 1u, "70 free-fp 基线 seq = 1");

        b10_reset();                 /* ① = 下限 */
        init_states(st, B10R_STATES);
        memset(&res, 0, sizeof(res));
        OPMINCHK(stfs_free_footprinted(&rq, &ufw.fw, &g, &res) == rc_base,
                 "70 free-fp ① = 下限 ⇒ 仍能过");
        OPMINCHK(res.footprint_seq == 1u, "70 free-fp ① 产物同值（seq）");

        b10_reset();                 /* ② 截断 + 毒饵 */
        init_states(st, B10R_STATES);
        ufw.fw.struct_size = min_b - 4u;
        *(uint32_t *)(void *)(ufw.raw + min_b - 4u) = 0xDEADBEEFu;
        memset(&res, 0x5A, sizeof(res));
        OPMINCHK(stfs_free_footprinted(&rq, &ufw.fw, &g, &res) == STFS_BLK_ERR_BADARG,
                 "70 free-fp ② 截断（下限-4）⇒ 仍拒（BADARG）");
        OPMINCHK(res.footprint_registered == (uint8_t)0x5A, "70 free-fp ② out 一字未写");
        OPMINCHK(count_used(st, B10R_STATES) == B10R_STATES, "70 free-fp ② 一个簇都没放（没走到释放）");
        ufw.fw.struct_size = min_b;

        b10_reset();                 /* ③ 更长 + 毒饵 */
        init_states(st, B10R_STATES);
        ufw.fw.struct_size = (uint32_t)sizeof(stfs_defrag_footprint_wiring_t) + 8u;
        *(uint32_t *)(void *)(ufw.raw + sizeof(stfs_defrag_footprint_wiring_t)) = 0xDEADBEEFu;
        memset(&res, 0, sizeof(res));
        OPMINCHK(stfs_free_footprinted(&rq, &ufw.fw, &g, &res) == rc_base,
                 "70 free-fp ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红）");
        ufw.fw.struct_size = min_b;
    }

    /* ── ④ stfs_defrag_footprint_wiring_t（defrag.c:1075：stfs_evaporate_footprinted）── */
    {
        stfs_cluster_state_t st[EVAP_STATES];
        stfs_cooling_gate_t g;
        stfs_evaporate_request_t rq;
        stfs_evaporate_extent_t ex[1];
        union {
            stfs_defrag_footprint_wiring_t fw;
            uint8_t raw[sizeof(stfs_defrag_footprint_wiring_t) + 8u];
        } ufw;
        stfs_evaporate_result_t res;
        const uint32_t min_b =
            (uint32_t)(offsetof(stfs_defrag_footprint_wiring_t, sink_cookie) +
                       sizeof(((stfs_defrag_footprint_wiring_t *)0)->sink_cookie));
        stfs_blk_status_t rc_base;

        b10_reset();
        init_states(st, EVAP_STATES);
        evap_ext(&ex[0], 0u, 2u);
        mk_evap(&rq, st, EVAP_STATES, 0xE0E0u, ex, 1u, 0u);
        mk_fp_wiring(&ufw.fw, b10_sink);
        mk_gate(&g, 20000u, 10000u, 100u, 500u, 1u);

        memset(&res, 0, sizeof(res));
        rc_base = stfs_evaporate_footprinted(&rq, &ufw.fw, &g, &res);
        OPMINCHK(rc_base == STFS_BLK_OK, "70 evap-fp 基线 ⇒ OK");
        OPMINCHK(res.footprint_first_seq == 1u, "70 evap-fp 基线 first seq = 1");

        b10_reset();                 /* ① = 下限 */
        init_states(st, EVAP_STATES);
        memset(&res, 0, sizeof(res));
        OPMINCHK(stfs_evaporate_footprinted(&rq, &ufw.fw, &g, &res) == rc_base,
                 "70 evap-fp ① = 下限 ⇒ 仍能过");
        OPMINCHK(res.footprint_first_seq == 1u, "70 evap-fp ① 产物同值（first seq）");

        b10_reset();                 /* ② 截断 + 毒饵 */
        init_states(st, EVAP_STATES);
        ufw.fw.struct_size = min_b - 4u;
        *(uint32_t *)(void *)(ufw.raw + min_b - 4u) = 0xDEADBEEFu;
        memset(&res, 0x5A, sizeof(res));
        OPMINCHK(stfs_evaporate_footprinted(&rq, &ufw.fw, &g, &res) == STFS_BLK_ERR_BADARG,
                 "70 evap-fp ② 截断（下限-4）⇒ 仍拒（BADARG）");
        OPMINCHK(res.footprint_registered == (uint8_t)0x5A, "70 evap-fp ② out 一字未写");
        OPMINCHK(count_used(st, EVAP_STATES) == EVAP_STATES, "70 evap-fp ② 一个簇都没放");
        ufw.fw.struct_size = min_b;

        b10_reset();                 /* ③ 更长 + 毒饵 */
        init_states(st, EVAP_STATES);
        ufw.fw.struct_size = (uint32_t)sizeof(stfs_defrag_footprint_wiring_t) + 8u;
        *(uint32_t *)(void *)(ufw.raw + sizeof(stfs_defrag_footprint_wiring_t)) = 0xDEADBEEFu;
        memset(&res, 0, sizeof(res));
        OPMINCHK(stfs_evaporate_footprinted(&rq, &ufw.fw, &g, &res) == rc_base,
                 "70 evap-fp ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红）");
        ufw.fw.struct_size = min_b;
    }

    /* ── ⑤ stfs_blk_alloc_options_t（alloc_state.c）：下限 = bad_cookie 末端（80）── */
    {
        union {
            stfs_blk_alloc_options_t o;
            uint8_t raw[sizeof(stfs_blk_alloc_options_t) + 8u];
        } uo;
        uint8_t scratch[STFS_BLK_ALLOC_CODES_BYTES(4u)];
        void *ctx = malloc((size_t)stfs_blk_alloc_ctx_bytes(NULL));
        const uint32_t min_b =
            (uint32_t)(offsetof(stfs_blk_alloc_options_t, bad_cookie) +
                       sizeof(((stfs_blk_alloc_options_t *)0)->bad_cookie));
        stfs_blk_status_t rc_base;

        OPMINCHK(min_b == (uint32_t)sizeof(stfs_blk_alloc_options_t),
                 "70 alloc-options 下限 == sizeof（80）：bad_cookie 是末字段且**真的被读**");
        if (ctx == NULL) {
            OPMINCHK(0, "70 alloc-options 取不到上下文内存");
        } else {
            memset(&uo, 0, sizeof(uo));
            uo.o.struct_size = (uint32_t)sizeof(stfs_blk_alloc_options_t);
            uo.o.total_clusters = 4u;
            uo.o.first_cluster = 0u;
            uo.o.cluster_size = 4096u;
            uo.o.scratch = scratch;
            uo.o.scratch_bytes = (uint32_t)sizeof(scratch);

            rc_base = stfs_blk_alloc_init((stfs_blk_alloc_ctx_t *)ctx, &uo.o);
            OPMINCHK(rc_base == STFS_BLK_OK, "70 alloc-options 基线 ⇒ OK");

            uo.o.struct_size = min_b;   /* ① = 下限 */
            OPMINCHK(stfs_blk_alloc_init((stfs_blk_alloc_ctx_t *)ctx, &uo.o) == rc_base,
                     "70 alloc-options ① = 下限 ⇒ 仍能过（rc 与基线相同）");

            /* ② 截断（下限-4 = 76：bad_cookie 上半截落在声明之外）+ 毒饵。
             *    闸门若被绕过，初始化会照常成功（OK）⇒ 红。 */
            uo.o.struct_size = min_b - 4u;
            *(uint32_t *)(void *)(uo.raw + (min_b - 4u)) = 0xDEADBEEFu;
            OPMINCHK(stfs_blk_alloc_init((stfs_blk_alloc_ctx_t *)ctx, &uo.o)
                         == STFS_BLK_ERR_BADARG,
                     "70 alloc-options ② 截断（下限-4）⇒ 仍拒（BADARG）");
            uo.o.struct_size = min_b;

            /* ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收 */
            uo.o.struct_size = (uint32_t)sizeof(stfs_blk_alloc_options_t) + 8u;
            *(uint32_t *)(void *)(uo.raw + sizeof(stfs_blk_alloc_options_t)) = 0xDEADBEEFu;
            OPMINCHK(stfs_blk_alloc_init((stfs_blk_alloc_ctx_t *)ctx, &uo.o) == rc_base,
                     "70 alloc-options ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红）");
            uo.o.struct_size = min_b;
            free(ctx);
        }
    }

    if (!fail) printf("70 additivity PASS (%u checks)\n", g_optsmin_checks);
    else       printf("70 additivity FAIL\n");
    return fail;
}

int stfs_run_defrag_reclaim_tests(void) {
    printf("== 包 70 批 70-E/70-G 验收测试：AC-70.11 / AC-70.12 / AC-70.13 ==\n");
    test_ac70_11();
    test_ac70_12();
    test_ac70_13();
    printf("== 包 70 B10 追加测试：搬动脚印（生产面 ＋ 内存面）==\n");
    test_b10_footprint();
    printf("== 包 70 B10-S4 追加测试：冷却闸门（释放过的簇什么时候才可复用）==\n");
    test_b10_cooling();
    printf("== 包 70 B10-R 追加测试：回收面的脚印与冷却（删除 / 回收 / 压力抢占）==\n");
    test_b10r_reclaim();
    test_g70_11_cluster_zero();
    printf("== 包 70 裁定 §1 追加测试：整块蒸发（区间留痕 + 回滚）==\n");
    test_evaporate_footprint();
    printf("== 包 70 B10-P3 追加测试：脚印退化（四级，整条淘汰）==\n");
    test_fp_degrade();
    printf("== 包 70 2026-12-14 追加测试：公共入参的加性尺寸下限（5 处）==\n");
    g_fails += (unsigned)stfs_run_opts_min_tests();
    printf("AC-70.G probe-call total on target probes = %llu\n",
           (unsigned long long)g_probe_calls);
    return (g_fails != 0u) ? 1 : 0;
}
