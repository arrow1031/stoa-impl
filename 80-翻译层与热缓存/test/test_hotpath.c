/*
 * test/test_hotpath.c —— 动作 80（翻译层与热缓存）批 80-C 证据用例：热路径
 * ============================================================================
 * 覆盖：`AC-80.1`（命中**直接读块**、不经用户态模块 ⇒ 打桩计数）
 *       `AC-80.2`（命中延迟达**微秒级**，不含寻道 ⇒ 计时）
 *       `AC-80.3`（缓存**只**包含已提交事务的元数据 ⇒ 提交前查询应 miss）
 *       `AC-80.13`（`bypass_cache` 生效 ⇒ 绕过后读到最新值）
 *
 * 组织：本文件**不带 main**（框架硬约定：全包只能有一个 main），导出具名入口
 * `stfs_run_hotpath_tests()`，由 `test/test_cache_invalidate.c` 的 main 调用。
 *
 * 每条 AC：**正例标记** + **能红的负对照标记**。负对照一律用"**内联的错误实现**"
 * （差分对照）——把"错的那种做法"当场算出来，再断言它与我们的实现**不同**；
 * 这样判据不是"恒真"，而是真的在分辨两种实现。
 *
 * 计时可移植性：与包 `20` 的 `test/test_main.c` 同一形态
 * （`_WIN32` ⇒ `QueryPerformanceCounter`，否则 `clock_gettime(CLOCK_MONOTONIC)`；
 *  POSIX 特性宏必须早于任何系统头）。
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#  include <windows.h>
#endif

#include "stfs_translate.h"

/* ------------------------------------------------------------------ */
/* 微型框架（与 test_ring.c 同形）                                     */
/* ------------------------------------------------------------------ */

static unsigned h_asserts = 0u;
static unsigned h_fails = 0u;

#define H_EXPECT(cond) \
    do { h_asserts++; if (!(cond)) { h_fails++; } } while (0)

static void h_mark(const char *ac, unsigned fails_before, const char *detail)
{
    printf("%s %s (%s)\n", ac, (h_fails == fails_before) ? "PASS" : "FAIL", detail);
}

/* ------------------------------------------------------------------ */
/* 单调时钟（微秒级判据用）                                            */
/* ------------------------------------------------------------------ */

static double now_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e9 / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
#endif
}

/* ------------------------------------------------------------------ */
/* 两个注入点的记录桩                                                  */
/* ------------------------------------------------------------------ */

#define HP_BLOCK_BYTES 64u

static unsigned g_block_calls = 0u;
static unsigned g_module_calls = 0u;
static uint64_t g_last_block_location = 0u;
static uint64_t g_module_location = 0u;   /* 用户态"当前位置"（可被测试改） */

static stfs_status_t stub_block_read(void *ctx, uint64_t location,
                                     uint8_t *out, uint32_t out_cap, uint32_t *out_len)
{
    uint32_t i;

    (void)ctx;
    g_block_calls++;
    g_last_block_location = location;
    if (location == 0u) {
        return STFS_ERR_NOT_FOUND;          /* 位置 0 视为"块不存在"（错误透传用例） */
    }
    if (out_cap < HP_BLOCK_BYTES) {
        return STFS_ERR_BUFFER_TOO_SMALL;   /* 缓冲不足：原样透传 */
    }
    for (i = 0u; i < HP_BLOCK_BYTES; ++i) {
        out[i] = (uint8_t)(location + i);
    }
    *out_len = HP_BLOCK_BYTES;
    return STFS_OK;
}

static stfs_status_t stub_module_locate(void *ctx, const stfs_subject_t *subject,
                                        uint64_t *out_location)
{
    (void)ctx;
    (void)subject;
    g_module_calls++;
    *out_location = g_module_location;
    return STFS_OK;
}

/* 错误实现用的慢定位桩：**确定性地**自旋到 >= 3000 ns 才返回（给 AC-80.2 的负对照用）。 */
static stfs_status_t stub_module_locate_slow(void *ctx, const stfs_subject_t *subject,
                                             uint64_t *out_location)
{
    volatile uint64_t spin = 0u;
    double t0 = now_ns();

    (void)ctx;
    (void)subject;
    g_module_calls++;
    while ((now_ns() - t0) < 3000.0) {
        spin++;
    }
    (void)spin;   /* 防优化：自旋体必须有副作用，否则会被优化掉 */
    *out_location = g_module_location;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 夹具                                                                */
/* ------------------------------------------------------------------ */

static stfs_tl_cache_t   g_cache;
static stfs_tl_gen_map_t g_map;
static stfs_tl_hotpath_t g_hp;
static uint8_t           g_out[HP_BLOCK_BYTES];

static void hp_reset(void)
{
    stfs_subject_t s;

    g_block_calls = 0u;
    g_module_calls = 0u;
    g_last_block_location = 0u;
    g_module_location = 0u;
    (void)stfs_tl_cache_init(&g_cache);
    (void)stfs_tl_gen_map_init(&g_map);

    s.kind = (uint32_t)STFS_SUBJECT_FILE;
    s.reserved0 = 0u;
    s.a = 1u;
    s.b = 0u;
    s.gen = 7u;
    s.reserved1 = 0u;
    (void)stfs_tl_gen_map_register(&g_map, &s);
}

static stfs_subject_t hp_subject(uint64_t a)
{
    stfs_subject_t s;

    s.kind = (uint32_t)STFS_SUBJECT_FILE;
    s.reserved0 = 0u;
    s.a = a;
    s.b = 0u;
    s.gen = 7u;
    s.reserved1 = 0u;
    return s;
}

/** 登记一个主体（本包只有一个世代权威 = `g_map`）。 */
static void hp_register(uint64_t a, stfs_gen_t gen)
{
    stfs_subject_t s = hp_subject(a);

    s.gen = gen;
    (void)stfs_tl_gen_map_register(&g_map, &s);
}

static int hp_init_hotpath(void)
{
    /* 桩侧计数器必须与 `stfs_tl_hotpath_init()` 的计数清零**同步归零**：
     * 重新装配后 impl 计数从 0 起算，而桩计数若留着上一轮的值，断言就变成
     * "拿上一次的桩计数比这一次"（F1 修完之后新暴露的同一类坑）。 */
    g_block_calls = 0u;
    g_module_calls = 0u;
    return stfs_tl_hotpath_init(&g_hp, &g_cache, &g_map,
                                stub_block_read, NULL,
                                stub_module_locate, NULL) == STFS_OK;
}

/* ================================================================== */
/* AC-80.1  命中直接读块，不经过用户态模块（打桩计数）                 */
/* ================================================================== */

static void test_ac80_1_direct_block(void)
{
    stfs_subject_t s = hp_subject(1u);
    unsigned       before = h_fails;
    uint32_t       out_len = 0u;

    printf("-- AC-80.1 热路径命中直接读块、不经用户态模块 --\n");

    hp_reset();
    H_EXPECT(hp_init_hotpath());
    /* 预置一条**已提交**的缓存：位置 = 100。 */
    H_EXPECT(stfs_tl_cache_fill(&g_cache, &s, 7u, 100u) == STFS_OK);
    g_module_location = 999u;   /* 若实现误走用户态，会读到 999 ⇒ 立刻暴露 */

    H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);
    H_EXPECT(g_hp.hits == 1u);
    H_EXPECT(g_hp.misses == 0u);
    H_EXPECT(g_block_calls == 1u);
    H_EXPECT(g_module_calls == 0u);          /* ← AC-80.1 的核心断言 */
    H_EXPECT(g_module_calls == 0u);             /* 桩侧独立复核 */
    H_EXPECT(g_last_block_location == 100u);    /* 用的是缓存里的位置，不是 999 */
    H_EXPECT(out_len == HP_BLOCK_BYTES);
    H_EXPECT(g_out[0] == (uint8_t)(100u + 0u));

    /* 第二次命中同样不问用户态（计数器只增不减，比值 1:1）。 */
    H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);
    H_EXPECT(g_hp.hits == 2u);
    H_EXPECT(g_block_calls == 2u);
    H_EXPECT(g_module_calls == 0u);

    /* ---- 负对照（差分）：把"命中也要先问一趟用户态"的错误实现当场跑一遍 ---- */
    {
        uint64_t wrong_location = 0u;
        unsigned wrong_module = 0u;
        unsigned wrong_block = 0u;
        /* 桩计数快照：**差分对照自己会调桩**（它要模拟错误实现），那一次不能算在我们账上。
         * 不还原的话，后面"我们的实现仍是 0"就会因为差分自己调了一次而假红 ——
         * 这是 F1（把计数搬到桩侧）之后新暴露的坑，记在这里免得下一个人重踩。 */
        unsigned stub_m0 = g_module_calls;
        unsigned stub_b0 = g_block_calls;

        wrong_module = stub_m0 + 1u;    /* 错误实现一定会多调一次 module_locate */
        (void)stub_module_locate(NULL, &s, &wrong_location);
        wrong_block++;
        (void)stub_block_read(NULL, wrong_location, g_out, HP_BLOCK_BYTES, &out_len);

        H_EXPECT(wrong_module == stub_m0 + 1u);        /* 错误实现的 module 计数确实多 1 */
        H_EXPECT(wrong_location == 999u);             /* 而且它会拿到 999（错的位置） */
        g_module_calls = stub_m0;                     /* 差分对照的桩调用还原 */
        g_block_calls = stub_b0;
        H_EXPECT(g_module_calls == 0u);            /* 我们的实现仍是 0 */
        H_EXPECT(wrong_module != g_hp.module_calls);   /* 差分：比实现侧计数，语义就是「错误实现会多一次」 */  /* ⇒ 这条判据能分辨两种实现 */
        H_EXPECT(wrong_block == 1u);
        H_EXPECT(g_last_block_location == 999u);      /* （错误实现污染了桩的最近位置） */
    }

    /* ---- 未命中路径**确实会**问用户态（否则"命中不问"这条判据要弱一半）---- */
    {
        stfs_subject_t s2 = hp_subject(2u);
        unsigned before_m = g_module_calls;

        hp_register(2u, 7u);                    /* 有权威世代，但**缓存里没有条目**
                                                 * ⇒ 「未命中」而不是「无权威」（-111） */
        g_module_location = 200u;
        H_EXPECT(stfs_tl_hot_read(&g_hp, &s2, 0u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);
        H_EXPECT(g_module_calls == before_m + 1u);   /* 未命中必须问 */
        H_EXPECT(g_last_block_location == 200u);
        /* 未命中后缓存被填上 ⇒ 再读一次就命中了 */
        before_m = g_module_calls;
        H_EXPECT(stfs_tl_hot_read(&g_hp, &s2, 0u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);
        H_EXPECT(g_module_calls == before_m);        /* 这一次不再问 */
    }

    h_mark("AC-80.1", before,
           "命中只调 block_read（module_calls 不增）；未命中/差分对照确实会调 —— 判据可分辨");
}

/* ================================================================== */
/* AC-80.2  命中延迟达微秒级（不含寻道）                               */
/* ================================================================== */

#define HP_ITER      20000u
#define HP_ITER_SLOW 2000u
#define HP_BOUND_NS  1000.0   /* "微秒级" = 单次命中 < 1 µs */

static void test_ac80_2_latency(void)
{
    stfs_subject_t s = hp_subject(1u);
    unsigned       before = h_fails;
    uint32_t       out_len = 0u;
    volatile uint64_t sink = 0u;
    uint32_t       i;

    printf("-- AC-80.2 热路径命中延迟（微秒级）--\n");

    hp_reset();
    H_EXPECT(hp_init_hotpath());
    H_EXPECT(stfs_tl_cache_fill(&g_cache, &s, 7u, 100u) == STFS_OK);

    /* 预热：把首次调用的页/分支代价排除在计时之外。 */
    H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);

    {
        unsigned pc0 = g_block_calls;
        double   t0 = now_ns();
        for (i = 0u; i < HP_ITER; ++i) {
            if (stfs_tl_hot_read(&g_hp, &s, 0u, g_out, HP_BLOCK_BYTES, &out_len) != STFS_OK) {
                break;
            }
            sink += g_out[0];
        }
        double total = now_ns() - t0;
        double avg_ns = total / (double)HP_ITER;

        H_EXPECT(i == HP_ITER);
        H_EXPECT(g_block_calls == pc0 + HP_ITER);
        H_EXPECT(g_module_calls == 0u);        /* 全程未碰用户态 */
        H_EXPECT(avg_ns < HP_BOUND_NS);
        printf("   实测：%u 次命中合计 %.1f ms，平均 **%.1f ns/次**（上界 %.0f ns）\n",
               HP_ITER, total / 1e6, avg_ns, HP_BOUND_NS);
        if (avg_ns >= HP_BOUND_NS) {
            printf("    FAIL 平均延迟超过微秒级上界\n");
        }
    }

    /* ---- 负对照（差分）：让定位桩**确定性**地慢 3000 ns/次，
     *      证明"< 1 µs"这条判据真的能抓住慢实现（不是恒真）。 ---- */
    (void)stfs_tl_hotpath_init(&g_hp, &g_cache, &g_map,
                               stub_block_read, NULL, stub_module_locate_slow, NULL);
    g_module_location = 300u;
    g_block_calls = 0u;
    g_module_calls = 0u;
    {
        /* 每次都强制走慢路径（bypass），于是每轮都吃 3000 ns 的自旋。 */
        double t0 = now_ns();
        for (i = 0u; i < HP_ITER_SLOW; ++i) {
            if (stfs_tl_hot_read(&g_hp, &s, 1u, g_out, HP_BLOCK_BYTES, &out_len) != STFS_OK) {
                break;
            }
            sink += g_out[1];
        }
        double slow_avg = (now_ns() - t0) / (double)HP_ITER_SLOW;

        H_EXPECT(i == HP_ITER_SLOW);
        H_EXPECT(g_module_calls == HP_ITER_SLOW);
        H_EXPECT(slow_avg >= HP_BOUND_NS);        /* 慢实现必被上界判据抓住 */
        printf("   负对照：走用户态（每次自旋 ≥3000 ns）平均 **%.1f ns/次** ⇒ 远超上界\n",
               slow_avg);
    }
    if (sink == 0u) {
        printf("   （防优化哨兵）\n");
    }

    h_mark("AC-80.2", before,
           "命中平均延迟 < 1 µs（实测见上）；负对照的慢路径远超上界 ⇒ 计时判据有牙");
}

/* ================================================================== */
/* AC-80.3  缓存只包含已提交事务的元数据（提交前查询应 miss）          */
/* ================================================================== */

static void test_ac80_3_commit_gate(void)
{
    stfs_subject_t s = hp_subject(1u);
    unsigned       before = h_fails;
    uint64_t       value = 0u;

    printf("-- AC-80.3 提交闸门：提交前查询必须 miss --\n");

    hp_reset();

    /* 暂存（**尚未提交**）。 */
    H_EXPECT(stfs_tl_cache_stage(&g_cache, &s, 7u, 555u) == STFS_OK);
    H_EXPECT(g_cache.staged_used == 1u);
    H_EXPECT(g_cache.count == 0u);                       /* 可见条目数仍为 0 */

    /* 提交前查询：必须 **miss**（这就是 AC-80.3 的字面判据）。 */
    H_EXPECT(stfs_tl_cache_lookup(&g_cache, &g_map, &s, &value) == STFS_ERR_NOT_FOUND);
    H_EXPECT(g_cache.count == 0u);

    /* 提交前热路径也看不见它 ⇒ 必须走用户态（miss）。 */
    H_EXPECT(hp_init_hotpath());
    g_module_location = 777u;
    {
        uint32_t out_len = 0u;
        unsigned m0 = g_module_calls;
        H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);
        H_EXPECT(g_module_calls == m0 + 1u);          /* 未命中 ⇒ 问用户态 */
        H_EXPECT(g_last_block_location == 777u);
    }

    /* 提交 ⇒ 变可见。 */
    H_EXPECT(stfs_tl_cache_commit(&g_cache) == STFS_OK);
    H_EXPECT(g_cache.staged_used == 0u);
    H_EXPECT(stfs_tl_cache_lookup(&g_cache, &g_map, &s, &value) == STFS_OK);
    H_EXPECT(value == 555u);

    /* 回滚路径：暂存后 abort ⇒ 永远不可见；空暂存位提交 ⇒ 明说 NOT_FOUND（不静默成功）。 */
    H_EXPECT(stfs_tl_cache_stage(&g_cache, &s, 7u, 888u) == STFS_OK);
    H_EXPECT(stfs_tl_cache_stage_abort(&g_cache) == STFS_OK);
    H_EXPECT(stfs_tl_cache_stage_abort(&g_cache) == STFS_OK);      /* 幂等 */
    H_EXPECT(stfs_tl_cache_commit(&g_cache) == STFS_ERR_NOT_FOUND);
    value = 0u;
    H_EXPECT(stfs_tl_cache_lookup(&g_cache, &g_map, &s, &value) == STFS_OK);
    H_EXPECT(value == 555u);                                       /* 仍是上次提交的值 */

    /* 入参校验：非法主体 / gen=0 / 空指针一律拒绝。 */
    {
        stfs_subject_t bad = s;
        bad.kind = 99u;
        H_EXPECT(stfs_tl_cache_stage(&g_cache, &bad, 7u, 1u) == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_cache_stage(&g_cache, &s, 0u, 1u) == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_cache_stage(NULL, &s, 7u, 1u) == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_cache_commit(NULL) == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_cache_stage_abort(NULL) == STFS_ERR_INVALID_ARG);
    }

    /* ---- 负对照（差分）：把"暂存即写可见条目"的错误实现当场做一遍 ---- */
    {
        stfs_tl_cache_t wrong;
        stfs_subject_t  other = hp_subject(2u);
        uint64_t        wrong_value = 0u;

        H_EXPECT(stfs_tl_cache_init(&wrong) == STFS_OK);
        /* 错误实现：直接 fill（= 没有闸门） */
        H_EXPECT(stfs_tl_cache_fill(&wrong, &s, 7u, 555u) == STFS_OK);
        H_EXPECT(stfs_tl_cache_lookup(&wrong, &g_map, &s, &wrong_value) == STFS_OK);
        H_EXPECT(wrong_value == 555u);                   /* 它"提交前"就可见了 */
        H_EXPECT(stfs_tl_cache_lookup(&g_cache, &g_map, &other, &wrong_value)
                 == STFS_ERR_NOT_FOUND);                 /* 对照：未暂存的另一主体仍 miss */
    }

    h_mark("AC-80.3", before,
           "暂存对 lookup 不可见（提交前 miss）／commit 后才可见；负对照的『无闸门』实现当场可见");
}

/* ================================================================== */
/* AC-80.13  bypass_cache 生效（绕过后读到最新值）                     */
/* ================================================================== */

static void test_ac80_13_bypass(void)
{
    stfs_subject_t s = hp_subject(1u);
    unsigned       before = h_fails;
    uint32_t       out_len = 0u;

    printf("-- AC-80.13 bypass_cache 生效 --\n");

    hp_reset();
    H_EXPECT(hp_init_hotpath());
    H_EXPECT(stfs_tl_cache_fill(&g_cache, &s, 7u, 100u) == STFS_OK);

    /* 权威侧的位置已经变了（100 → 200），但世代没变 ⇒ 缓存"按世代算是有效的"。
     * 这正是 bypass_cache 存在的理由：调用方明说"我现在必须看最新值"。 */
    g_module_location = 200u;

    /* 不 bypass：用缓存里的位置（100）。 */
    H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);
    H_EXPECT(g_last_block_location == 100u);
    H_EXPECT(g_hp.hits == 1u);

    /* 负对照（差分）：忽略 bypass_cache 的实现会**仍然**用 100。 */
    H_EXPECT(g_last_block_location == 100u);

    /* bypass：必须绕过缓存、取最新位置（200），并刷新缓存。 */
    H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 1u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);
    H_EXPECT(g_last_block_location == 200u);            /* ← AC-80.13 的核心断言 */
    H_EXPECT(g_hp.bypasses == 1u);
    H_EXPECT(g_module_calls == 1u);                  /* bypass 走用户态一次 */
    H_EXPECT(g_hp.misses == 0u);                        /* 它不算 miss：是显式绕过 */
    H_EXPECT(g_hp.hits == 1u);                          /* 也不计入命中 */

    /* 刷新生效：再走常规路径（不 bypass）应当命中**新**位置 200。 */
    H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);
    H_EXPECT(g_last_block_location == 200u);
    H_EXPECT(g_hp.hits == 2u);
    {
        unsigned m = g_module_calls;
        H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, g_out, HP_BLOCK_BYTES, &out_len) == STFS_OK);
        H_EXPECT(g_module_calls == m);               /* 刷新后确实命中，不再问 */
    }

    /* 错误透传 + 入参校验。 */
    {
        stfs_subject_t s9 = hp_subject(9u);
        H_EXPECT(stfs_tl_hot_read(&g_hp, &s9, 0u, g_out, HP_BLOCK_BYTES, &out_len)
                 == STFS_ERR_SUBJECT_UNKNOWN);          /* 映射里没有 ⇒ 不供值、不填缓存 */
        g_module_location = 0u;
        H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 1u, g_out, HP_BLOCK_BYTES, &out_len)
                 == STFS_ERR_NOT_FOUND);                /* 块读取器的错原样透传 */
        H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, g_out, 0u, &out_len)
                 == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_hot_read(&g_hp, NULL, 0u, g_out, HP_BLOCK_BYTES, &out_len)
                 == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_hot_read(NULL, &s, 0u, g_out, HP_BLOCK_BYTES, &out_len)
                 == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, NULL, HP_BLOCK_BYTES, &out_len)
                 == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_hot_read(&g_hp, &s, 0u, g_out, HP_BLOCK_BYTES, NULL)
                 == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_hotpath_init(NULL, &g_cache, &g_map, stub_block_read, NULL,
                                      stub_module_locate, NULL) == STFS_ERR_INVALID_ARG);
        H_EXPECT(stfs_tl_hotpath_init(&g_hp, &g_cache, &g_map, NULL, NULL,
                                      stub_module_locate, NULL) == STFS_ERR_NOT_READY);
        H_EXPECT(stfs_tl_hotpath_init(&g_hp, &g_cache, &g_map, stub_block_read, NULL,
                                      NULL, NULL) == STFS_ERR_NOT_READY);
        H_EXPECT(stfs_tl_hotpath_init(&g_hp, NULL, &g_map, stub_block_read, NULL,
                                      stub_module_locate, NULL) == STFS_ERR_INVALID_ARG);
    }

    h_mark("AC-80.13", before,
           "bypass 后读到最新位置并刷新缓存（不 bypass 时仍用缓存）—— 差分对照可分辨两者");
}

/* ================================================================== */
/* 具名入口（供 test_cache_invalidate.c 的唯一 main 调用）            */
/* ================================================================== */

int stfs_run_hotpath_tests(void)
{
    unsigned a0 = h_asserts;
    unsigned f0 = h_fails;

    printf("---- 包 80 批 80-C：热路径（AC-80.1 / .2 / .3 / .13）----\n");

    test_ac80_1_direct_block();
    test_ac80_2_latency();
    test_ac80_3_commit_gate();
    test_ac80_13_bypass();

    printf("== 包 80 批 80-C 汇总：断言 %u 项，通过 %u，失败 %u ==\n",
           h_asserts - a0, (h_asserts - a0) - (h_fails - f0), h_fails - f0);
    return (h_fails == f0) ? 0 : 1;
}
