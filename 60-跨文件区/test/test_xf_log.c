/*
 * test/test_xf_log.c — 包 60 · AC-60.13：跨文件区日志区（盘上留痕 + 权威状态源）
 * ============================================================================
 *
 * 本文件**不提供 main**：唯一运行器在 test_authority.c 的 main()。
 * 对外一个入口 `stfs_run_xf_log_tests()`：跑完打印 `AC-60.13 PASS/FAIL`，返回失败条数。
 *
 * 判据（7 条，每条都配能红的负对照）：
 *   J1 半写窗口不可见：记录已写、头 committed 未增 ⇒ 重放**看不见**该条。
 *   J2 已提交未抹除 ⇒ 重放得到 CONFIRMED，接既有恢复表 ⇒ 动作 ERASE（**不另立词汇**）。
 *   J3 单槽校验坏一位 ⇒ **只丢该槽并点名**，其余槽照常重放（不整片放弃、不静默吞）。
 *   J4 未知 state ⇒ 计入 unknown_state 并收场 UNKNOWN_STATE，**不猜**成已知态、不入 records。
 *   J5 重放结果与"逐条 commit 后的内存表"逐字段相同。
 *   J6 重放**不写盘**：write_calls == 0，且假设备的写计数在重放期间不增。
 *   J7 区满 ⇒ commit_begin 返回 FULL 且 committed 不动（不落半条）。
 *
 * 纪律：本文件在 test/ 内，允许用 <stdio.h>；无动态分配；无运行期断言。
 */

#include <stdio.h>
#include <stdint.h>

#include "../stfs_crossfile.h"
#include "../xf_internal.h"   /* 公开面收窄批：实现面声明 */

/* ── 假设备：一块字节数组 + 写/读计数（判据 J6 的证据源） ─────────────── */
#define XL_REGION_BYTES 4096u

static uint8_t  g_disk[XL_REGION_BYTES];
static uint32_t g_writes = 0u;
static uint32_t g_reads  = 0u;
static int32_t  g_write_fail_at = -1;   /* >= 0 ⇒ 第 N 次写失败（模拟 IO 失败） */
static uint32_t g_write_seq = 0u;

static int32_t xl_write(void *ctx, uint64_t off, const uint8_t *bytes, uint32_t len)
{
    uint32_t i;

    (void)ctx;
    g_writes += 1u;
    if (g_write_fail_at >= 0 && g_write_seq == (uint32_t)g_write_fail_at) {
        g_write_seq += 1u;
        return -1;                      /* 该笔写失败 */
    }
    g_write_seq += 1u;
    if (off + (uint64_t)len > (uint64_t)XL_REGION_BYTES) {
        return -1;                      /* 越界：绝不悄悄截断 */
    }
    for (i = 0u; i < len; i++) {
        g_disk[(uint32_t)off + i] = bytes[i];
    }
    return 0;
}

static int32_t xl_read(void *ctx, uint64_t off, uint8_t *bytes, uint32_t len)
{
    uint32_t i;

    (void)ctx;
    g_reads += 1u;
    if (off + (uint64_t)len > (uint64_t)XL_REGION_BYTES) {
        return -1;
    }
    for (i = 0u; i < len; i++) {
        bytes[i] = g_disk[(uint32_t)off + i];
    }
    return 0;
}

/* 校验算法替身：加法校验（本层不替 50/40 选算法，测试里任选一种即可）。 */
static uint8_t xl_check(void *ctx, const uint8_t *bytes, uint32_t len)
{
    uint32_t i;
    uint8_t s = 0u;

    (void)ctx;
    for (i = 0u; i < len; i++) {
        s = (uint8_t)(s + bytes[i]);
    }
    return s;
}

/* ── 断言宏：与包内其它用例同风格（数条数 + 打印失败点） ──────────────── */
static unsigned g_checks = 0u;
static unsigned g_fails  = 0u;

static void xl_chk(int cond, const char *what)
{
    g_checks += 1u;
    if (!cond) {
        g_fails += 1u;
        printf("  [fail] %s\n", what);
    }
}

static stfs_xf_log_t g_log;

static void xl_reset(void)
{
    uint32_t i;
    for (i = 0u; i < XL_REGION_BYTES; i++) {
        g_disk[i] = 0u;
    }
    g_writes = 0u;
    g_reads = 0u;
    g_write_seq = 0u;
    g_write_fail_at = -1;
}

static int xl_bind(uint32_t capacity)
{
    xl_reset();
    return (int)stfs_xf_log_bind(&g_log, 0u, 1u, XL_REGION_BYTES, STFS_XF_LOG_HEAD_BYTES,
                                 capacity, 7u,
                                 xl_write, NULL, xl_read, NULL, xl_check, NULL);
}

static void xl_mk_rec(stfs_xf_record_t *r, uint32_t entry_id, uint32_t folder_id,
                      uint32_t file_id, uint64_t lba, uint32_t clusters)
{
    r->entry_id = entry_id;
    r->folder_id = folder_id;
    r->file_id = file_id;
    r->src_side = STFS_XF_SIDE_PRESENT;
    r->dst_conf = STFS_XF_DST_CONFIRMED;
    r->clusters = clusters;
    r->lba = lba;
    r->live = 1u;
}

/* 一次完整的"提交一条"（begin → write → end）。 */
static int xl_commit_one(const stfs_xf_record_t *r, uint8_t state)
{
    int rc = (int)stfs_xf_region_commit_begin(&g_log);
    if (rc != STFS_XF_OK) {
        return rc;
    }
    rc = (int)stfs_xf_record_write(&g_log, r, state, NULL);
    if (rc != STFS_XF_OK) {
        return rc;
    }
    return (int)stfs_xf_region_commit_end(&g_log);
}

/* ══════════════════════════════════════════════════════════════════════
 * J8：重放 → 条目表重建（盘上是权威状态源）
 *
 * 判据（人类 2026-11-11 定）：
 *   J8-a 重建出的表与"逐条 commit 出来的表"**逐字段相同**（含 count / live_count / next_lba）；
 *   J8-b **负对照**：重放里少一条（模拟"跳过一条"）⇒ 表必须与逐条 commit 的**不同**；
 *        否则这条判据就是在测空气（表恒等也照样过）。
 *   J8-c live 由 state 推出：只有 COMMITTED 算在册，其余四态都不在册。
 * ══════════════════════════════════════════════════════════════════════ */
static int xl_table_eq(const stfs_xf_table_t *a, const stfs_xf_table_t *b)
{
    uint32_t i;

    if (a->count != b->count || a->live_count != b->live_count ||
        a->next_lba != b->next_lba) {
        return 0;
    }
    for (i = 0u; i < a->count; i++) {
        if (a->records[i].entry_id != b->records[i].entry_id ||
            a->records[i].folder_id != b->records[i].folder_id ||
            a->records[i].file_id != b->records[i].file_id ||
            a->records[i].src_side != b->records[i].src_side ||
            a->records[i].dst_conf != b->records[i].dst_conf ||
            a->records[i].clusters != b->records[i].clusters ||
            a->records[i].lba != b->records[i].lba ||
            a->records[i].live != b->records[i].live) {
            return 0;
        }
    }
    return 1;
}

static void xl_test_rebuild(void)
{
    stfs_xf_table_t ref;
    stfs_xf_table_t got;
    stfs_xf_replay_report_t rep;
    stfs_xf_replay_report_t cut;
    stfs_xf_record_t r;
    stfs_xf_record_t r2;
    stfs_xf_record_t r3;
    int rc;

    /* 参考表：逐条 commit（lba 由 commit 顺序分配，从 1000 起）。 */
    xl_chk(stfs_xf_table_init(&ref, 1000u, NULL, NULL) == STFS_XF_OK, "J8 参考表 init");
    xl_mk_rec(&r,  71u, 7u, 701u, 0u, 8u);
    xl_mk_rec(&r2, 72u, 7u, 702u, 0u, 8u);
    xl_mk_rec(&r3, 73u, 7u, 703u, 0u, 8u);
    xl_chk(stfs_xf_commit(&ref, &r)  == STFS_XF_OK, "J8 参考表 commit #1");
    xl_chk(stfs_xf_commit(&ref, &r2) == STFS_XF_OK, "J8 参考表 commit #2");
    xl_chk(stfs_xf_commit(&ref, &r3) == STFS_XF_OK, "J8 参考表 commit #3");

    /* 同样三条记录经日志区提交 → 重放 → 重建。 */
    xl_chk(xl_bind(8u) == (int)STFS_XF_OK, "J8 bind capacity=8");
    xl_mk_rec(&r,  71u, 7u, 701u, 1000u, 8u);
    xl_mk_rec(&r2, 72u, 7u, 702u, 1008u, 8u);
    xl_mk_rec(&r3, 73u, 7u, 703u, 1016u, 8u);
    xl_chk(xl_commit_one(&r,  STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK, "J8 log commit #1");
    xl_chk(xl_commit_one(&r2, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK, "J8 log commit #2");
    xl_chk(xl_commit_one(&r3, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK, "J8 log commit #3");
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK && rep.count == 3u,
           "J8 replay returns 3 records");

    xl_chk(stfs_xf_table_init(&got, 1000u, NULL, NULL) == STFS_XF_OK, "J8 目标表 init");
    rc = (int)stfs_xf_table_rebuild_from_replay(&got, &rep, 1000u);
    xl_chk(rc == STFS_XF_OK, "J8 rebuild OK");
    xl_chk(xl_table_eq(&got, &ref) == 1,
           "J8-a rebuilt table == table built by per-record commit (field by field)");
    xl_chk(got.count == 3u && got.live_count == 3u && got.next_lba == 1024u,
           "J8-a count/live_count/next_lba (high-water) match");

    /* J8-a2 **有间隙的 lba**：这条才是"用的是记在盘上的 lba"的真正判据。
     *
     * 为什么必须单列：上面那组记录的 lba 是**连续**的（1000/1008/1016），
     * "按盘上 lba" 与 "重新顺序分配" 会得出**同一个表** ⇒ 那条判据分不出两种实现
     * （实测：把 rebuild 的 `t->next_lba = r->lba` 注掉，J8-a 照样过）。
     * 故这里故意让 lba 有间隙（1000 / 2000 / 3000），顺序分配会得到 1000/1008/1016，两者必不同。 */
    xl_chk(xl_bind(8u) == (int)STFS_XF_OK, "J8-a2 bind capacity=8");
    xl_mk_rec(&r,  81u, 8u, 801u, 1000u, 8u);
    xl_mk_rec(&r2, 82u, 8u, 802u, 2000u, 8u);
    xl_mk_rec(&r3, 83u, 8u, 803u, 3000u, 8u);
    xl_chk(xl_commit_one(&r,  STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK, "J8-a2 log #1");
    xl_chk(xl_commit_one(&r2, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK, "J8-a2 log #2");
    xl_chk(xl_commit_one(&r3, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK, "J8-a2 log #3");
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK && rep.count == 3u, "J8-a2 replay");
    xl_chk(stfs_xf_table_init(&got, 1000u, NULL, NULL) == STFS_XF_OK, "J8-a2 表 init");
    xl_chk(stfs_xf_table_rebuild_from_replay(&got, &rep, 1000u) == STFS_XF_OK, "J8-a2 rebuild");
    xl_chk(got.records[0].lba == 1000u && got.records[1].lba == 2000u &&
               got.records[2].lba == 3000u,
           "J8-a2 the rebuilt table uses the lba RECORDED ON DISK (gaps preserved)");
    xl_chk(got.next_lba == 3008u,
           "J8-a2 next_lba is the HIGH-WATER mark (3000+8), not the last row end of a sequential run");

    /* J8-b **负对照**：少一条 ⇒ 表必须不同（否则判据在测空气）。 */
    cut = rep;
    cut.count = 2u;
    xl_chk(stfs_xf_table_init(&got, 1000u, NULL, NULL) == STFS_XF_OK, "J8 负对照表 init");
    xl_chk(stfs_xf_table_rebuild_from_replay(&got, &cut, 1000u) == STFS_XF_OK,
           "J8 负对照 rebuild OK");
    xl_chk(xl_table_eq(&got, &ref) == 0,
           "J8-b NEGATIVE CONTROL: dropping one replayed record makes the table DIFFER");

    /* J8-b 第二种：条数相同但某条 lba 被改 ⇒ 也必须不同（不是只看条数）。 */
    cut = rep;
    cut.records[1].lba = 9999u;
    xl_chk(stfs_xf_table_init(&got, 1000u, NULL, NULL) == STFS_XF_OK, "J8 负对照2 表 init");
    xl_chk(stfs_xf_table_rebuild_from_replay(&got, &cut, 1000u) == STFS_XF_OK,
           "J8 负对照2 rebuild OK");
    xl_chk(xl_table_eq(&got, &ref) == 0,
           "J8-b NEGATIVE CONTROL 2: a perturbed lba makes the table DIFFER (not just count)");

    /* J8-c live 由 state 推出：把一条改成 DISTRIBUTED ⇒ 它不在册。 */
    xl_chk(xl_bind(8u) == (int)STFS_XF_OK, "J8-c bind capacity=8");
    xl_mk_rec(&r,  71u, 7u, 701u, 1000u, 8u);
    xl_mk_rec(&r2, 72u, 7u, 702u, 1008u, 8u);
    xl_chk(xl_commit_one(&r,  STFS_XF_REC_STATE_COMMITTED)   == (int)STFS_XF_OK, "J8-c #1");
    xl_chk(xl_commit_one(&r2, STFS_XF_REC_STATE_DISTRIBUTED) == (int)STFS_XF_OK, "J8-c #2");
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK && rep.count == 2u, "J8-c replay");
    xl_chk(stfs_xf_table_init(&got, 1000u, NULL, NULL) == STFS_XF_OK, "J8-c 表 init");
    xl_chk(stfs_xf_table_rebuild_from_replay(&got, &rep, 1000u) == STFS_XF_OK, "J8-c rebuild");
    xl_chk(got.records[0].live == 1u && got.records[1].live == 0u,
           "J8-c COMMITTED stays live, DISTRIBUTED is not live");
    xl_chk(got.live_count == 1u, "J8-c live_count counts only COMMITTED");

    /* 入参纪律。 */
    xl_chk(stfs_xf_table_rebuild_from_replay(NULL, &rep, 0u) == STFS_XF_ERR_NULL,
           "J8 null table => NULL");
    xl_chk(stfs_xf_table_rebuild_from_replay(&got, NULL, 0u) == STFS_XF_ERR_NULL,
           "J8 null report => NULL");
}

/* ══════════════════════════════════════════════════════════════════════
 * J10：**带落盘的即时提交**（裁定 2026-11-12 §3）
 *
 * 为什么：`stfs_xf_commit()` 只动内存表、绝不调用 write_fn —— 定调要的是「中途意外停止时，
 * 老文件夹 + 跨越区的日志还在盘上」。只有内存表的提交在"中途停住"时什么都留不下。
 *
 * 判据（**正向面必须有**，否则"必须落盘"只会恒红或恒绿）：
 *   J10-a **正向面**：正常提交 3 条 ⇒ OK、盘上真有字节（写回调被调用）、表 3 行、
 *         重放 3 条、逐字段相同。
 *   J10-b 负对照：同一区里一条走落盘、一条只走内存 ⇒ 重放**只看到落盘那条**
 *         （"不落盘 ⇒ 恢复不到"）。
 *   J10-c 负对照：崩在"记录已落盘、表还没跟"之间 ⇒ 重放能把它找回来（至少一次）。
 *   J10-d 负对照：表侧预校验拒（重复 entry_id）⇒ `DUP` 且**一个字节都不写**
 *         （加闸门必须同时证明它在正常形态下不响）。
 * ══════════════════════════════════════════════════════════════════════ */
static void xl_test_durable_commit(void)
{
    stfs_xf_table_t t;
    stfs_xf_replay_report_t rep;
    stfs_xf_record_t r1;
    stfs_xf_record_t r2;
    stfs_xf_record_t r3;
    uint32_t w_before;

    /* ── J10-a 正向面 ── */
    xl_chk(xl_bind(8u) == (int)STFS_XF_OK, "J10-a bind");
    xl_chk(stfs_xf_table_init(&t, 1000u, NULL, NULL) == STFS_XF_OK, "J10-a table init");
    xl_mk_rec(&r1, 91u, 9u, 901u, 0u, 8u);
    xl_mk_rec(&r2, 92u, 9u, 902u, 0u, 8u);
    xl_mk_rec(&r3, 93u, 9u, 903u, 0u, 8u);
    w_before = g_writes;
    xl_chk(stfs_xf_commit_durable(&t, &g_log, &r1, STFS_XF_REC_STATE_COMMITTED) == STFS_XF_OK,
           "J10-a durable commit #1");
    xl_chk(stfs_xf_commit_durable(&t, &g_log, &r2, STFS_XF_REC_STATE_COMMITTED) == STFS_XF_OK,
           "J10-a durable commit #2");
    xl_chk(stfs_xf_commit_durable(&t, &g_log, &r3, STFS_XF_REC_STATE_COMMITTED) == STFS_XF_OK,
           "J10-a durable commit #3");
    xl_chk(g_writes > w_before,
           "J10-a 盘上**真有字节**（写回调被调用）—— 这是「落盘」的唯一硬证据");
    xl_chk(t.count == 3u && t.live_count == 3u, "J10-a 表 3 行、全在册");
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK && rep.count == 3u,
           "J10-a 重放看到 3 条");
    xl_chk(rep.records[0].entry_id == 91u && rep.records[0].lba == 1000u &&
               rep.records[1].lba == 1008u && rep.records[2].lba == 1016u,
           "J10-a 重放里的 lba 与表分配的一致（1000/1008/1016）");
    xl_chk(t.records[0].lba == rep.records[0].lba &&
               t.records[1].lba == rep.records[1].lba &&
               t.records[2].lba == rep.records[2].lba,
           "J10-a 表与盘上日志记的是**同一个 lba**");

    /* ── J10-b 负对照：不落盘 ⇒ 恢复不到 ── */
    xl_chk(xl_bind(8u) == (int)STFS_XF_OK, "J10-b bind");
    xl_chk(stfs_xf_table_init(&t, 1000u, NULL, NULL) == STFS_XF_OK, "J10-b table init");
    xl_mk_rec(&r1, 94u, 9u, 904u, 0u, 8u);
    xl_mk_rec(&r2, 95u, 9u, 905u, 0u, 8u);
    xl_chk(stfs_xf_commit_durable(&t, &g_log, &r1, STFS_XF_REC_STATE_COMMITTED) == STFS_XF_OK,
           "J10-b 一条落盘");
    xl_chk(stfs_xf_commit(&t, &r2) == STFS_XF_OK, "J10-b 一条只走内存（旧的即时提交）");
    xl_chk(t.count == 2u, "J10-b 内存表里有 2 行（两条都「提交」了）");
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK && rep.count == 1u,
           "J10-b 重放**只看到落盘的那条** ⇒ 不落盘 = 恢复不到");
    xl_chk(rep.records[0].entry_id == 94u, "J10-b 恢复回来的是落盘的那条");

    /* ── J10-c 负对照：崩在"记录已落盘、表还没跟"之间 ── */
    xl_chk(xl_bind(8u) == (int)STFS_XF_OK, "J10-c bind");
    xl_chk(stfs_xf_table_init(&t, 1000u, NULL, NULL) == STFS_XF_OK, "J10-c table init");
    xl_mk_rec(&r1, 96u, 9u, 906u, 1000u, 8u);
    xl_chk(stfs_xf_region_commit_begin(&g_log) == (int)STFS_XF_OK, "J10-c begin");
    xl_chk(stfs_xf_record_write(&g_log, &r1, STFS_XF_REC_STATE_COMMITTED, NULL) ==
               (int)STFS_XF_OK,
           "J10-c 记录落盘");
    xl_chk(stfs_xf_region_commit_end(&g_log) == (int)STFS_XF_OK, "J10-c 提交点");
    /* **故意不跟表**：这就是"中途停住"。 */
    xl_chk(t.count == 0u, "J10-c 表还没跟（模拟断电时刻）");
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK && rep.count == 1u,
           "J10-c 重放把那条找回来了（跨区日志在盘上 ⇒ 中途停住不丢）");
    xl_chk(stfs_xf_table_rebuild_from_replay(&t, &rep, 1000u) == STFS_XF_OK && t.count == 1u &&
               t.records[0].entry_id == 96u,
           "J10-c 从盘上重放能重建出那张表");

    /* ── J10-d 负对照：预校验拒 ⇒ 一个字节都不写 ── */
    xl_chk(xl_bind(8u) == (int)STFS_XF_OK, "J10-d bind");
    xl_chk(stfs_xf_table_init(&t, 1000u, NULL, NULL) == STFS_XF_OK, "J10-d table init");
    xl_mk_rec(&r1, 97u, 9u, 907u, 0u, 8u);
    xl_chk(stfs_xf_commit_durable(&t, &g_log, &r1, STFS_XF_REC_STATE_COMMITTED) == STFS_XF_OK,
           "J10-d 先落一条");
    w_before = g_writes;
    xl_chk(stfs_xf_commit_durable(&t, &g_log, &r1, STFS_XF_REC_STATE_COMMITTED) ==
               STFS_XF_ERR_DUP,
           "J10-d 重复 entry_id ⇒ DUP（表侧预校验先拒）");
    xl_chk(g_writes == w_before,
           "J10-d 被拒时**一个字节都不写**（不把落不了地的东西写进盘上日志）");
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK && rep.count == 1u,
           "J10-d 盘上仍只有那一条（拒绝没有留半份）");

    /* 入参纪律。 */
    xl_chk(stfs_xf_commit_durable(NULL, &g_log, &r1, 0u) == STFS_XF_ERR_NULL, "J10 null table");
    xl_chk(stfs_xf_commit_durable(&t, NULL, &r1, 0u) == STFS_XF_ERR_NULL, "J10 null log");
    xl_chk(stfs_xf_commit_durable(&t, &g_log, NULL, 0u) == STFS_XF_ERR_NULL, "J10 null rec");
    xl_chk(stfs_xf_commit_durable(&t, &g_log, &r1, STFS_XF_REC_STATE_COUNT) ==
               STFS_XF_ERR_UNKNOWN_STATE,
           "J10 未知 state ⇒ 不落（写入端就拒）");
}

int stfs_run_xf_log_tests(void)
{
    stfs_xf_record_t r1;
    stfs_xf_record_t r2;
    stfs_xf_replay_report_t rep;
    stfs_xf_log_rec_t back;
    stfs_xf_recovery_input_t in;
    stfs_xf_recovery_verdict_t v;
    unsigned before = g_fails;
    uint32_t writes_before;
    int rc;

    printf("== 包 60 AC-60.13：日志区（盘上留痕 + 权威状态源）==\n");

    /* ── 锚点：格式常量自洽（魔数必须真的是那四个字符的小端） ─────────── */
    xl_chk((uint32_t)'X' | ((uint32_t)'F' << 8) | ((uint32_t)'L' << 16) |
           ((uint32_t)'1' << 24) == STFS_XF_LOG_HEAD_MAGIC,
           "J0 head magic is 'XFL1' little-endian");
    xl_chk((uint32_t)'X' | ((uint32_t)'F' << 8) | ((uint32_t)'R' << 16) |
           ((uint32_t)'1' << 24) == STFS_XF_LOG_REC_MAGIC,
           "J0 record magic is 'XFR1' little-endian");
    xl_chk(STFS_XF_LOG_REC_BYTES == 32u && STFS_XF_LOG_HEAD_BYTES == 64u,
           "J0 record 32 B / head 64 B (layout is the format)");
    xl_chk(STFS_XF_REC_STATE_COUNT == 5u && STFS_XF_REC_STATE_COMPLETED == 3u,
           "J0 five states, values pinned to the recovery table rows");

    /* ── 入参纪律 ─────────────────────────────────────────────────────── */
    xl_chk(stfs_xf_log_bind(NULL, 0u, 1u, 4096u, 64u, 4u, 1u,
                            xl_write, NULL, xl_read, NULL, xl_check, NULL) == STFS_XF_ERR_NULL,
           "J0 null log => NULL");
    xl_chk(xl_bind(0u) == (int)STFS_XF_ERR_RANGE, "J0 capacity 0 => RANGE");
    xl_chk(xl_bind(STFS_XF_LOG_SLOT_MAX + 1u) == (int)STFS_XF_ERR_RANGE,
           "J0 capacity > slot max => RANGE (no clamping)");
    xl_chk(stfs_xf_log_bind(&g_log, 0u, 1u, 4096u, 8u, 4u, 1u,
                            xl_write, NULL, xl_read, NULL, xl_check, NULL) == STFS_XF_ERR_RANGE,
           "J0 head_bytes < 64 => RANGE");
    xl_chk(stfs_xf_log_bind(&g_log, 0u, 1u, 128u, 64u, 4u, 1u,
                            xl_write, NULL, xl_read, NULL, xl_check, NULL) == STFS_XF_ERR_RANGE,
           "J0 region too small for head+slots => RANGE (entry-time, not later)");

    /* ── J7：区满不落半条 ─────────────────────────────────────────────── */
    xl_chk(xl_bind(2u) == (int)STFS_XF_OK, "J7 bind capacity=2");
    xl_mk_rec(&r1, 11u, 1u, 101u, 1000u, 4u);
    xl_chk(xl_commit_one(&r1, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK,
           "J7 first commit OK");
    xl_mk_rec(&r2, 12u, 1u, 102u, 1004u, 4u);
    xl_chk(xl_commit_one(&r2, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK,
           "J7 second commit OK");
    xl_chk(g_log.committed == 2u, "J7 committed == 2 after two commits");
    xl_chk(stfs_xf_region_commit_begin(&g_log) == STFS_XF_ERR_FULL,
           "J7 begin on a full region => FULL");
    xl_chk(g_log.committed == 2u && g_log.pending == 0u,
           "J7 FULL leaves committed/pending untouched (no half record)");

    /* ── J1：半写窗口不可见（记录已写、头未提交） ─────────────────────── */
    xl_chk(xl_bind(4u) == (int)STFS_XF_OK, "J1 bind capacity=4");
    xl_mk_rec(&r1, 21u, 1u, 201u, 2000u, 8u);
    xl_chk(xl_commit_one(&r1, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK,
           "J1 commit #1 (head now exists with committed=1)");
    xl_mk_rec(&r2, 22u, 1u, 202u, 2008u, 8u);
    xl_chk(stfs_xf_region_commit_begin(&g_log) == (int)STFS_XF_OK, "J1 begin #2");
    xl_chk(stfs_xf_record_write(&g_log, &r2, STFS_XF_REC_STATE_COMMITTED, NULL) ==
               (int)STFS_XF_OK,
           "J1 record #2 written to disk");
    /* **故意不调 commit_end** —— 这就是"断电落在记录与头之间"。 */
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK,
           "J1 replay after a half-write window is OK (head itself is sound)");
    xl_chk(rep.committed == 1u && rep.count == 1u,
           "J1 half-written record is INVISIBLE to replay (committed=1, count=1)");
    xl_chk(rep.records[0].entry_id == 21u,
           "J1 the visible record is #1, not the half-written #2");

    /* ── J6：重放不写盘 ───────────────────────────────────────────────── */
    writes_before = g_writes;
    (void)stfs_xf_replay_run(&g_log, &rep);
    xl_chk(g_writes == writes_before,
           "J6 replay issues ZERO writes (device write counter unchanged)");
    xl_chk(rep.write_calls == 0u, "J6 report.write_calls == 0");

    /* ── J2：已提交未抹除 ⇒ CONFIRMED ⇒ 恢复表动作 ERASE ─────────────── */
    xl_chk(xl_bind(4u) == (int)STFS_XF_OK, "J2 bind capacity=4");
    xl_mk_rec(&r1, 31u, 2u, 301u, 3000u, 16u);
    xl_chk(xl_commit_one(&r1, STFS_XF_REC_STATE_CONFIRMED) == (int)STFS_XF_OK,
           "J2 commit a CONFIRMED record (target confirmed, source NOT erased)");
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK && rep.count == 1u,
           "J2 replay returns the record");
    xl_chk(rep.records[0].state == STFS_XF_REC_STATE_CONFIRMED,
           "J2 replayed state is CONFIRMED (recovery table row 3)");
    in.entry_id = rep.records[0].entry_id;
    in.distributed = 1u;
    in.dst_confirmed = 1u;
    in.src_erased = 0u;
    rc = (int)stfs_xf_recover_row(&in, &v);
    xl_chk(rc == STFS_XF_OK && v.row == STFS_XF_RROW_CONFIRMED &&
               v.action == STFS_XF_REC_ERASE,
           "J2 the replayed state maps to the EXISTING recovery table => ERASE (no second vocabulary)");
    /* 负对照：把 src_erased 翻成 1 ⇒ 行号与动作都必须变（证明上面不是恒真）。 */
    in.src_erased = 1u;
    rc = (int)stfs_xf_recover_row(&in, &v);
    xl_chk(rc == STFS_XF_OK && v.row == STFS_XF_RROW_COMPLETED &&
               v.action == STFS_XF_REC_NONE,
           "J2 negative control: flipping src_erased changes row/action (the mapping is not constant)");

    /* ── J3：单槽坏一位 ⇒ 只丢该槽并点名 ─────────────────────────────── */
    xl_chk(xl_bind(4u) == (int)STFS_XF_OK, "J3 bind capacity=4");
    xl_mk_rec(&r1, 41u, 3u, 401u, 4000u, 4u);
    xl_chk(xl_commit_one(&r1, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK, "J3 commit #1");
    xl_mk_rec(&r2, 42u, 3u, 402u, 4004u, 4u);
    xl_chk(xl_commit_one(&r2, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK, "J3 commit #2");
    /* 把槽 0 的记录体翻一位（不动头）⇒ 该槽校验必坏。 */
    g_disk[STFS_XF_LOG_HEAD_BYTES + 5u] = (uint8_t)(g_disk[STFS_XF_LOG_HEAD_BYTES + 5u] ^ 0x01u);
    rc = (int)stfs_xf_replay_run(&g_log, &rep);
    xl_chk(rc == (int)STFS_XF_ERR_CHECK,
           "J3 a corrupted slot makes the replay report CHECK (not silently OK)");
    xl_chk(rep.skipped == 1u && rep.skipped_slot[0] == 0u,
           "J3 the bad slot is SKIPPED and NAMED (slot 0)");
    xl_chk(rep.count == 1u && rep.records[0].entry_id == 42u,
           "J3 the OTHER slot is still replayed (no whole-region give-up)");

    /* ── J4：未知 state ⇒ 不猜 ────────────────────────────────────────── */
    xl_chk(xl_bind(4u) == (int)STFS_XF_OK, "J4 bind capacity=4");
    xl_mk_rec(&r1, 51u, 4u, 501u, 5000u, 4u);
    xl_chk(stfs_xf_region_commit_begin(&g_log) == (int)STFS_XF_OK, "J4 begin");
    xl_chk(stfs_xf_record_write(&g_log, &r1, STFS_XF_REC_STATE_COUNT, NULL) ==
               (int)STFS_XF_ERR_UNKNOWN_STATE,
           "J4 the WRITE side refuses an unknown state (never persist what cannot be read)");
    /* 被拒的那次**不消耗提交点**：同一个 pending 槽仍可提交一条合法记录。 */
    xl_chk(stfs_xf_record_write(&g_log, &r1, STFS_XF_REC_STATE_COMMITTED, NULL) ==
               (int)STFS_XF_OK,
           "J4 a rejected write does not burn the commit slot (the same slot still takes a legal record)");
    xl_chk(stfs_xf_region_commit_end(&g_log) == (int)STFS_XF_OK, "J4 end");
    /* 手工把该槽的 state 字节改成 9 并重算校验（模拟"旧版本写的未来状态"）。 */
    {
        uint32_t base = STFS_XF_LOG_HEAD_BYTES;
        g_disk[base + 28u] = 9u;
        g_disk[base + 31u] = xl_check(NULL, &g_disk[base], STFS_XF_LOG_REC_BYTES - 1u);
    }
    rc = (int)stfs_xf_replay_run(&g_log, &rep);
    xl_chk(rc == (int)STFS_XF_ERR_UNKNOWN_STATE,
           "J4 an unknown state => UNKNOWN_STATE (never guessed into a known state)");
    xl_chk(rep.unknown_state == 1u && rep.count == 0u,
           "J4 the unknown record is COUNTED but NOT returned in records[]");

    /* ── J5：重放 ≡ 逐条 commit 后的内存表（逐字段） ─────────────────── */
    xl_chk(xl_bind(4u) == (int)STFS_XF_OK, "J5 bind capacity=4");
    xl_mk_rec(&r1, 61u, 5u, 601u, 6000u, 8u);
    xl_chk(xl_commit_one(&r1, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK, "J5 commit #1");
    xl_mk_rec(&r2, 62u, 5u, 602u, 6008u, 8u);
    xl_chk(xl_commit_one(&r2, STFS_XF_REC_STATE_CONFIRMED) == (int)STFS_XF_OK, "J5 commit #2");
    xl_chk(stfs_xf_replay_run(&g_log, &rep) == (int)STFS_XF_OK && rep.count == 2u,
           "J5 replay returns both records");
    xl_chk(rep.records[0].entry_id == r1.entry_id &&
               rep.records[0].folder_id == r1.folder_id &&
               rep.records[0].file_id == r1.file_id &&
               rep.records[0].lba == r1.lba &&
               rep.records[0].clusters == r1.clusters,
           "J5 record #1 field-by-field identical to what was committed");
    xl_chk(rep.records[1].entry_id == r2.entry_id &&
               rep.records[1].lba == r2.lba &&
               rep.records[1].state == STFS_XF_REC_STATE_CONFIRMED,
           "J5 record #2 field-by-field identical (including state)");
    xl_chk(rep.records[0].src_side == (uint8_t)r1.src_side &&
               rep.records[0].dst_conf == (uint8_t)r1.dst_conf,
           "J5 side flags survive the round trip");

    /* ── 单条读回：槽号越界 / 未 bind ────────────────────────────────── */
    xl_chk(stfs_xf_record_read(&g_log, 4u, &back) == STFS_XF_ERR_RANGE,
           "slot >= capacity => RANGE");
    xl_chk(stfs_xf_record_read(&g_log, 0u, &back) == STFS_XF_OK && back.entry_id == 61u,
           "slot 0 reads back record #1");
    xl_chk(stfs_xf_record_read(&g_log, 0u, NULL) == STFS_XF_ERR_NULL, "null out => NULL");

    /* ── IO 失败：头写不成功 ⇒ committed 不动（该条仍不可见） ─────────── */
    xl_chk(xl_bind(4u) == (int)STFS_XF_OK, "IO bind capacity=4");
    xl_mk_rec(&r1, 71u, 6u, 701u, 7000u, 4u);
    xl_chk(stfs_xf_region_commit_begin(&g_log) == (int)STFS_XF_OK, "IO begin");
    g_write_fail_at = 1;   /* 第 2 笔写 = 头那笔 */
    xl_chk(stfs_xf_record_write(&g_log, &r1, STFS_XF_REC_STATE_COMMITTED, NULL) ==
               (int)STFS_XF_OK,
           "IO record write (the 1st write) succeeds");
    xl_chk(stfs_xf_region_commit_end(&g_log) == (int)STFS_XF_ERR_IO,
           "IO head write failure => IO");
    xl_chk(g_log.committed == 0u,
           "IO failed commit leaves committed at 0 (record stays invisible)");

    /* ── 失败后挂起态必须清掉：一次 IO 错不能把日志区永久卡在 BADSTATE ── */
    {
        /* ① record_write 落盘失败 → 未提交即不可见，begin 的挂起态清掉 */
        xl_chk(xl_bind(4u) == (int)STFS_XF_OK, "IO-abort bind capacity=4");
        xl_mk_rec(&r1, 81u, 7u, 801u, 8000u, 4u);
        xl_chk(stfs_xf_region_commit_begin(&g_log) == (int)STFS_XF_OK,
               "IO-abort record: begin");
        g_write_fail_at = (int32_t)g_write_seq;   /* 下一笔 = 记录写，失败 */
        xl_chk(stfs_xf_record_write(&g_log, &r1, STFS_XF_REC_STATE_COMMITTED, NULL) ==
                   (int)STFS_XF_ERR_IO,
               "IO-abort record: write failure => IO");
        xl_chk(g_log.pending == 0u && g_log.pending_slot == 0u,
               "IO-abort record: pending/pending_slot cleared after write IO failure");
        g_write_fail_at = -1;
        xl_chk(xl_commit_one(&r1, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK,
               "IO-abort record: next commit AFTER a failed record write succeeds");
        xl_chk(g_log.committed == 1u,
               "IO-abort record: failed write is invisible; only the retry is committed");

        /* ② commit_end 头写失败 → 记录不可见；挂起态清掉，后续 begin 可继续 */
        xl_mk_rec(&r2, 82u, 7u, 802u, 8008u, 4u);
        xl_chk(stfs_xf_region_commit_begin(&g_log) == (int)STFS_XF_OK,
               "IO-abort head: begin");
        g_write_fail_at = (int32_t)(g_write_seq + 1u); /* 记录写成功，下一笔头写失败 */
        xl_chk(stfs_xf_record_write(&g_log, &r2, STFS_XF_REC_STATE_COMMITTED, NULL) ==
                   (int)STFS_XF_OK,
               "IO-abort head: record write succeeds");
        xl_chk(stfs_xf_region_commit_end(&g_log) == (int)STFS_XF_ERR_IO,
               "IO-abort head: head write failure => IO");
        xl_chk(g_log.pending == 0u && g_log.pending_slot == 0u &&
                   g_log.committed == 1u,
               "IO-abort head: pending cleared, committed unchanged");
        g_write_fail_at = -1;
        xl_chk(xl_commit_one(&r2, STFS_XF_REC_STATE_COMMITTED) == (int)STFS_XF_OK,
               "IO-abort head: next commit AFTER a failed commit_end succeeds");
        xl_chk(g_log.committed == 2u,
               "IO-abort head: retry commits the record (no permanent BADSTATE)");
    }

    xl_test_rebuild();
    xl_test_durable_commit();

    if (g_fails == before) {
        printf("AC-60.13 PASS (on-disk footprint: single commit point, half-write invisible, "
               "replay read-only, unknown state not guessed; %u checks)\n", g_checks);
    } else {
        printf("AC-60.13 FAIL\n");
    }
    return (int)(g_fails - before);
}
