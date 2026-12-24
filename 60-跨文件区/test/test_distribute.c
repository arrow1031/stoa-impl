/*
 * test_distribute.c —— 动作 60（跨文件区）批 60-B 验收用例：分发管线
 *
 * 覆盖：
 *   AC-60.1  即时回报：慢分发回调不落在即时路径上（比值 <= 2 且回调零调用）
 *   AC-60.2  逐条抹除：只分发 A 时，A 的条目消失、B/C 条目逐项不变
 *   AC-60.3  按文件夹聚合、一次顺序写入（LBA 单调且连续）
 *
 * 本文件**不含 main**：入口为 stfs_run_distribute_tests()，返回失败用例条数，
 * 由 test/test_authority.c 的 main 调用并并入失败计数（全包只允许一个 main）。
 *
 * 统一口径：分发用注入的假写入回调记录写序列 trace；
 * 本批不碰真盘、不定义盘上布局，起始 LBA 与簇数全部由用例给出。
 */

#include <stdio.h>
#include <time.h>
#include "../stfs_crossfile.h"

#define STFS_T1_REPS    20000u    /* 即时路径重复次数（放大到可被 clock() 分辨） */
#define STFS_T1_SPINS   1000000u  /* 慢回调的自旋次数 */
#define STFS_T1_ENTRIES 16u

static int stfs_d_failures = 0;

static void stfs_d_report(const char *ac, int ok, const char *detail)
{
    if (ok) {
        printf("%s PASS (%s)\n", ac, detail);
    } else {
        printf("%s FAIL (%s)\n", ac, detail);
        stfs_d_failures++;
    }
}

static uint32_t stfs_d_spin_sink = 0u;

typedef struct {
    uint32_t calls;
} stfs_d_counter_t;

static int32_t stfs_d_write_fast(void *ctx, uint32_t folder_id, uint32_t batch_id,
                                 uint64_t lba, uint32_t clusters)
{
    (void)ctx; (void)folder_id; (void)batch_id; (void)lba; (void)clusters;
    return STFS_XF_OK;
}

static int32_t stfs_d_write_slow(void *ctx, uint32_t folder_id, uint32_t batch_id,
                                 uint64_t lba, uint32_t clusters)
{
    volatile uint32_t acc = 0u;
    uint32_t i;

    (void)ctx; (void)folder_id; (void)batch_id; (void)lba; (void)clusters;
    for (i = 0u; i < STFS_T1_SPINS; ++i) {
        acc = acc + i;
    }
    stfs_d_spin_sink = acc;
    return STFS_XF_OK;
}

static int32_t stfs_d_write_count(void *ctx, uint32_t folder_id, uint32_t batch_id,
                                  uint64_t lba, uint32_t clusters)
{
    stfs_d_counter_t *c = (stfs_d_counter_t *)ctx;

    (void)folder_id; (void)lba; (void)clusters;
    c->calls++;
    (void)batch_id;
    return STFS_XF_OK;
}

static stfs_xf_record_t stfs_d_rec(uint32_t entry_id, uint32_t folder_id,
                                   uint32_t clusters)
{
    stfs_xf_record_t r;

    r.entry_id  = entry_id;
    r.folder_id = folder_id;
    r.file_id   = entry_id;
    r.src_side  = STFS_XF_SIDE_PRESENT;
    r.dst_conf  = STFS_XF_DST_CONFIRMED;
    r.clusters  = clusters;
    r.lba       = 0u;
    r.live      = 0u;
    return r;
}

static int stfs_d_same(const stfs_xf_record_t *a, const stfs_xf_record_t *b)
{
    if (a->entry_id != b->entry_id) { return 0; }
    if (a->folder_id != b->folder_id) { return 0; }
    if (a->file_id != b->file_id) { return 0; }
    if (a->src_side != b->src_side) { return 0; }
    if (a->dst_conf != b->dst_conf) { return 0; }
    if (a->clusters != b->clusters) { return 0; }
    if (a->lba != b->lba) { return 0; }
    if (a->live != b->live) { return 0; }
    return 1;
}

static int stfs_d_contiguous(const stfs_xf_trace_t *tr, uint32_t from, uint32_t to)
{
    uint32_t i;

    for (i = from + 1u; i < to; ++i) {
        if (tr->writes[i].lba !=
            (tr->writes[i - 1u].lba + (uint64_t)tr->writes[i - 1u].clusters)) {
            return 0;
        }
    }
    return 1;
}

/* ---------------------------------------------------------------- */
/* AC-60.1：即时回报，不等分发完成                                    */
/* ---------------------------------------------------------------- */

static void stfs_d_case_60_1(void)
{
    stfs_xf_table_t  t;
    stfs_xf_trace_t  trace;
    stfs_xf_record_t rec;
    stfs_d_counter_t counter;
    clock_t          fast_ticks;
    clock_t          slow_ticks;
    clock_t          write_ticks;
    clock_t          inline_ticks;
    double           fast_per;
    double           ratio;
    double           neg_ratio;
    char             detail[192];
    uint32_t         rep;
    uint32_t         k;
    int              ok;

    counter.calls = 0u;

    fast_ticks = clock();
    for (rep = 0u; rep < STFS_T1_REPS; ++rep) {
        (void)stfs_xf_table_init(&t, 1000u, stfs_d_write_fast, NULL);
        for (k = 0u; k < STFS_T1_ENTRIES; ++k) {
            rec = stfs_d_rec(k + 1u, 7u, 4u);
            (void)stfs_xf_commit(&t, &rec);
        }
    }
    fast_ticks = clock() - fast_ticks;

    slow_ticks = clock();
    for (rep = 0u; rep < STFS_T1_REPS; ++rep) {
        (void)stfs_xf_table_init(&t, 1000u, stfs_d_write_slow, NULL);
        for (k = 0u; k < STFS_T1_ENTRIES; ++k) {
            rec = stfs_d_rec(k + 1u, 7u, 4u);
            (void)stfs_xf_commit(&t, &rec);
        }
    }
    slow_ticks = clock() - slow_ticks;

    /* 结构性证据：即时路径期间注入的回调一次都不该被调用。 */
    (void)stfs_xf_table_init(&t, 1000u, stfs_d_write_count, &counter);
    for (k = 0u; k < STFS_T1_ENTRIES; ++k) {
        rec = stfs_d_rec(k + 1u, 7u, 4u);
        (void)stfs_xf_commit(&t, &rec);
    }

    /* 写跨文件区耗时：一次完整分发（注入慢回调），供人判读。 */
    (void)stfs_xf_table_init(&t, 1000u, stfs_d_write_slow, NULL);
    for (k = 0u; k < STFS_T1_ENTRIES; ++k) {
        rec = stfs_d_rec(k + 1u, 7u, 4u);
        (void)stfs_xf_commit(&t, &rec);
    }
    stfs_xf_trace_init(&trace);
    write_ticks = clock();
    (void)stfs_xf_distribute(&t, 7u, &trace);
    write_ticks = clock() - write_ticks;

    /* 负对照：把分发直接做在即时路径里（提交 + 立刻分发同段完成）。 */
    inline_ticks = clock();
    (void)stfs_xf_table_init(&t, 1000u, stfs_d_write_slow, NULL);
    for (k = 0u; k < STFS_T1_ENTRIES; ++k) {
        rec = stfs_d_rec(k + 1u, 7u, 4u);
        (void)stfs_xf_commit(&t, &rec);
    }
    stfs_xf_trace_init(&trace);
    (void)stfs_xf_distribute(&t, 7u, &trace);
    inline_ticks = clock() - inline_ticks;

    if (fast_ticks <= 0) { fast_ticks = 1; }
    if (slow_ticks <= 0) { slow_ticks = 1; }
    ratio = (double)slow_ticks / (double)fast_ticks;
    fast_per = (double)fast_ticks / (double)STFS_T1_REPS;
    if (fast_per <= 0.0) { fast_per = 1e-9; }
    neg_ratio = (double)inline_ticks / fast_per;

    ok = (counter.calls == 0u) && (ratio <= 2.0);
    sprintf(detail,
            "slow/fast 即时路径比值=%.2f (<=2); 即时路径/次=%.6fs; 写跨文件区/次=%.6fs",
            ratio,
            (double)fast_ticks / (double)CLOCKS_PER_SEC / (double)STFS_T1_REPS,
            (double)write_ticks / (double)CLOCKS_PER_SEC);
    stfs_d_report("AC-60.1", ok, detail);

    sprintf(detail, "negative control: 即时路径内联分发比值=%.0f > 2 -> 该用例必红",
            neg_ratio);
    stfs_d_report("AC-60.1", neg_ratio > 2.0, detail);
}

/* ---------------------------------------------------------------- */
/* AC-60.2：逐条抹除，只有被分发文件的条目消失                        */
/* ---------------------------------------------------------------- */

static void stfs_d_case_60_2(void)
{
    stfs_xf_table_t  t;
    stfs_xf_trace_t  trace;
    stfs_xf_record_t rec;
    stfs_xf_record_t snap_b;
    stfs_xf_record_t snap_c;
    int32_t          rc;
    int              ok;
    uint32_t         i;

    /* 文件 A（文件夹 1）两条转译条目；文件 B（文件夹 2）、文件 C（文件夹 3）各一条。 */
    (void)stfs_xf_table_init(&t, 8000u, stfs_d_write_fast, NULL);
    rec = stfs_d_rec(101u, 1u, 2u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(102u, 1u, 3u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(201u, 2u, 4u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(301u, 3u, 5u); (void)stfs_xf_commit(&t, &rec);

    snap_b = t.records[2];
    snap_c = t.records[3];

    stfs_xf_trace_init(&trace);
    rc = stfs_xf_distribute(&t, 1u, &trace);

    ok = (rc == STFS_XF_OK) ? 1 : 0;
    ok = ok && (t.records[0].live == 0u);            /* A 的条目逐条消失 */
    ok = ok && (t.records[1].live == 0u);
    ok = ok && stfs_d_same(&t.records[2], &snap_b);  /* B 条目逐项不变 */
    ok = ok && stfs_d_same(&t.records[3], &snap_c);  /* C 条目逐项不变 */
    ok = ok && (t.live_count == 2u);
    stfs_d_report("AC-60.2", ok,
                  "distribute(A/folder=1): A 2 条已抹除; B/C 条目逐项不变; live=2");

    /* 负对照：把"逐条抹除"写成"清整批"（整表 live 清零）必被逐项断言判红。 */
    (void)stfs_xf_table_init(&t, 8000u, stfs_d_write_fast, NULL);
    rec = stfs_d_rec(101u, 1u, 2u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(102u, 1u, 3u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(201u, 2u, 4u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(301u, 3u, 5u); (void)stfs_xf_commit(&t, &rec);
    snap_b = t.records[2];
    snap_c = t.records[3];
    for (i = 0u; i < t.count; ++i) { t.records[i].live = 0u; }

    ok = (t.records[0].live == 0u) && (t.records[1].live == 0u) &&
         stfs_d_same(&t.records[2], &snap_b) && stfs_d_same(&t.records[3], &snap_c);
    stfs_d_report("AC-60.2", ok == 0,
                  "negative control: 整批清零实现被逐项断言判红");
}

/* ---------------------------------------------------------------- */
/* AC-60.3：按文件夹聚合、一次顺序写入、LBA 连续                       */
/* ---------------------------------------------------------------- */

static void stfs_d_case_60_3(void)
{
    stfs_xf_table_t  t;
    stfs_xf_trace_t  trace;
    stfs_xf_trace_t  small;
    stfs_xf_record_t rec;
    stfs_xf_record_t snap;
    char             detail[192];
    int32_t          rc;
    uint32_t         i;
    int              ok;

    (void)stfs_xf_table_init(&t, 100u, stfs_d_write_fast, NULL);
    /* 文件夹 7：三个文件，各一条条目。 */
    rec = stfs_d_rec(11u, 7u, 2u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(12u, 7u, 3u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(13u, 7u, 1u); (void)stfs_xf_commit(&t, &rec);
    /* 文件夹 9：两个文件。 */
    rec = stfs_d_rec(21u, 9u, 4u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(22u, 9u, 2u); (void)stfs_xf_commit(&t, &rec);

    stfs_xf_trace_init(&trace);
    rc = stfs_xf_distribute(&t, 7u, &trace);

    ok = (rc == STFS_XF_OK) ? 1 : 0;
    ok = ok && (trace.batch_count == 1u);   /* 整个文件夹只发起一次分发批次 */
    ok = ok && (trace.write_count == 3u);   /* 每个文件一次写调用，不重不漏 */
    ok = ok && stfs_d_contiguous(&trace, 0u, trace.write_count);
    for (i = 0u; i < trace.write_count; ++i) {
        if (trace.writes[i].folder_id != 7u) { ok = 0; }
        if (trace.writes[i].batch_id != trace.writes[0].batch_id) { ok = 0; }
    }
    ok = ok && (t.records[3].live == 1u) && (t.records[4].live == 1u);  /* 别的文件夹不抹 */
    sprintf(detail,
            "folder=7: trace 起始 LBA=%lu 批次数=%u 写次数=%u 总簇数=%u; LBA 单调连续",
            (unsigned long)trace.writes[0].lba, (unsigned)trace.batch_count,
            (unsigned)trace.write_count, (unsigned)trace.total_clusters);
    stfs_d_report("AC-60.3", ok, detail);

    /* 另一个文件夹：新批次号，且两批之间不交错。 */
    rc = stfs_xf_distribute(&t, 9u, &trace);
    ok = (rc == STFS_XF_OK) ? 1 : 0;
    ok = ok && (trace.batch_count == 2u);
    ok = ok && (trace.write_count == 5u);
    ok = ok && stfs_d_contiguous(&trace, 0u, trace.write_count);
    for (i = 3u; i < trace.write_count; ++i) {
        if (trace.writes[i].folder_id != 9u) { ok = 0; }
        if (trace.writes[i].batch_id == trace.writes[0].batch_id) { ok = 0; }
    }
    ok = ok && (t.live_count == 0u);
    sprintf(detail,
            "folder=9: 批次数=%u 写次数=%u 总簇数=%u; 两文件夹批次互不交错",
            (unsigned)trace.batch_count, (unsigned)trace.write_count,
            (unsigned)trace.total_clusters);
    stfs_d_report("AC-60.3", ok, detail);

    /* 边界：trace 槽位不足 -> 明确拒绝，且不写、不抹除。 */
    (void)stfs_xf_table_init(&t, 100u, stfs_d_write_fast, NULL);
    rec = stfs_d_rec(31u, 5u, 2u); (void)stfs_xf_commit(&t, &rec);
    rec = stfs_d_rec(32u, 5u, 3u); (void)stfs_xf_commit(&t, &rec);
    snap = t.records[0];
    stfs_xf_trace_init(&small);
    small.write_count = STFS_XF_TRACE_MAX_WRITES - 1u;
    rc = stfs_xf_distribute(&t, 5u, &small);
    ok = (rc == STFS_XF_ERR_CAPACITY) ? 1 : 0;
    ok = ok && (small.write_count == (STFS_XF_TRACE_MAX_WRITES - 1u));
    ok = ok && (small.batch_count == 0u);
    ok = ok && stfs_d_same(&t.records[0], &snap);
    stfs_d_report("AC-60.3", ok,
                  "boundary: trace 槽位不足 -> CAPACITY，不写 trace、不抹除条目");
}

int stfs_run_distribute_tests(void)
{
    printf("== 包 60 批 60-B：分发管线 ==\n");
    stfs_d_case_60_1();
    stfs_d_case_60_2();
    stfs_d_case_60_3();
    if (stfs_d_failures == 0) {
        printf("== 批 60-B：全部检查通过 ==\n");
    } else {
        printf("== 批 60-B：失败 %d 项 ==\n", stfs_d_failures);
    }
    return stfs_d_failures;
}
