/*
 * test/test_cache_invalidate.c —— 动作 80（翻译层与热缓存）批 80-A 证据用例
 *
 * 覆盖（本包**唯一** main）：
 *   AC-80.4  世代号不匹配即失效，且**不依赖**收到失效通知
 *   AC-80.5  失效通知幂等、可丢失、可乱序、可重放（四种乱序注入均正确）
 *   AC-80.6  一次变更只失效它触及的主体（其他主体 gen 与缓存不变）
 *
 * 组织：每条 AC 一个**正例标记** + 一个**负对照标记**。负对照都是"预期报错 / 预期差异"，
 * 打印 `AC-80.x PASS (negative control: ...)` 表示**如期成立**；任一断言不成立即打印
 * `FAIL` 并让 main 返回非零 —— 证据不可能"无声通过"。
 *
 * 用例自身带一个**断言计数器**，最后打印 `断言 N 项，通过 X，失败 Y`，
 * 使门禁输出里的数字可直接被引用（FREEZE.md / README.md 的数字抄自这里）。
 */

#include <stdio.h>
#include "stfs_translate.h"

static unsigned g_asserts = 0u;
static unsigned g_fails = 0u;

#define TL_EXPECT(cond) \
    do { g_asserts++; if (!(cond)) { g_fails++; } } while (0)

static void tl_mark(const char *ac, unsigned fails_before, const char *detail)
{
    printf("%s %s (%s)\n", ac, (g_fails == fails_before) ? "PASS" : "FAIL", detail);
}

static stfs_subject_t subj(uint32_t kind, uint64_t a, uint64_t b, stfs_gen_t gen)
{
    stfs_subject_t s;

    s.kind = kind;
    s.reserved0 = 0u;
    s.a = a;
    s.b = b;
    s.gen = gen;
    s.reserved1 = 0u;
    return s;
}

static stfs_status_t notify(stfs_tl_gen_map_t *map, stfs_seq_t seq,
                            const stfs_subject_t *subjects, uint32_t count)
{
    stfs_subject_invalidate_options_t opts;

    opts.struct_size = (uint32_t)sizeof(opts);
    opts.subject_count = count;
    opts.since_seq = seq;
    opts.reserved0 = 0u;
    opts.subjects = subjects;
    return stfs_tl_subject_invalidate(map, &opts);
}

/* ================================================================== */
/* AC-80.4  世代号不匹配即失效，且不依赖收到通知                       */
/* ================================================================== */

static void test_ac80_4(void)
{
    stfs_tl_gen_map_t map;
    stfs_tl_cache_t   cache;
    stfs_subject_t    s = subj((uint32_t)STFS_SUBJECT_FILE, 7u, 0u, 5u);
    uint64_t          value = 0u;
    stfs_status_t     rc_hit;
    stfs_status_t     rc_stale;
    stfs_status_t     rc_again;
    unsigned          before;

    printf("== AC-80.4：世代号校验是版本比较，不依赖收到通知 ==\n");

    /* ---- 正例 ---- */
    before = g_fails;
    TL_EXPECT(stfs_tl_gen_map_init(&map) == STFS_OK);
    TL_EXPECT(stfs_tl_cache_init(&cache) == STFS_OK);
    TL_EXPECT(stfs_tl_gen_map_register(&map, &s) == STFS_OK);
    TL_EXPECT(stfs_tl_cache_fill(&cache, &s, 5u, 0x1234u) == STFS_OK);

    rc_hit = stfs_tl_cache_lookup(&cache, &map, &s, &value);
    TL_EXPECT(rc_hit == STFS_OK);
    TL_EXPECT(value == 0x1234u);

    /* 权威递增：变更提交路径就地推进世代，**不发任何失效通知**。 */
    TL_EXPECT(stfs_tl_gen_map_bump(&map, &s, 6u) == STFS_OK);

    value = 0u;
    rc_stale = stfs_tl_cache_lookup(&cache, &map, &s, &value);
    TL_EXPECT(rc_stale == STFS_ERR_SUBJECT_STALE);   /* 通知全丢也能发现陈旧 */
    TL_EXPECT(value == 0u);                          /* 失败时 out 参数不得被写 */

    rc_again = stfs_tl_cache_lookup(&cache, &map, &s, &value);
    TL_EXPECT(rc_again == STFS_ERR_NOT_FOUND);       /* 陈旧条目已就地丢弃 */
    TL_EXPECT(cache.count == 0u);

    /* 世代号只许递增：不递增的权威递增必须被拒。 */
    TL_EXPECT(stfs_tl_gen_map_bump(&map, &s, 6u) == STFS_ERR_VERSION_MISMATCH);

    tl_mark("AC-80.4", before,
            "gen 5->6（无通知）后查询 rc=-110 陈旧，再查 rc=-40 已丢弃；不递增的递增被拒 -5");

    /* ---- 负对照：把"收到过通知"与"发现陈旧"解耦 ---- */
    before = g_fails;
    {
        stfs_tl_gen_map_t map2;
        stfs_tl_cache_t   cache2;
        stfs_subject_t    t = subj((uint32_t)STFS_SUBJECT_FILE, 8u, 0u, 5u);
        stfs_subject_t    u = subj((uint32_t)STFS_SUBJECT_FOLDER_LOG, 3u, 0u, 9u);
        uint64_t          v2 = 0u;
        stfs_status_t     rc2;

        TL_EXPECT(stfs_tl_gen_map_init(&map2) == STFS_OK);
        TL_EXPECT(stfs_tl_cache_init(&cache2) == STFS_OK);
        TL_EXPECT(stfs_tl_gen_map_register(&map2, &t) == STFS_OK);
        TL_EXPECT(stfs_tl_cache_fill(&cache2, &t, 5u, 0x55u) == STFS_OK);

        /* 通知通道"有活动"，但这条通知点名的**不是** T。 */
        TL_EXPECT(notify(&map2, 1u, &u, 1u) == STFS_OK);

        /* T 的世代只由权威路径推进，针对 T 的通知**一条都没有**。 */
        TL_EXPECT(stfs_tl_gen_map_bump(&map2, &t, 6u) == STFS_OK);

        rc2 = stfs_tl_cache_lookup(&cache2, &map2, &t, &v2);
        /* 列表式失效（只失效通知点名的条目）会在此返回 STFS_OK ⇒ 本断言就是它的牙。 */
        TL_EXPECT(rc2 == STFS_ERR_SUBJECT_STALE);
        TL_EXPECT(v2 == 0u);
    }
    tl_mark("AC-80.4", before,
            "negative control: 收到无关通知 + 本主体通知全丢 -> 仍报陈旧 -110（列表式失效会误判为命中）");
}

/* ================================================================== */
/* AC-80.5  失效通知幂等、可丢失、可乱序、可重放                       */
/* ================================================================== */

enum {
    TL_MODE_CANONICAL = 0,
    TL_MODE_IDEMPOTENT,
    TL_MODE_LOSSY,
    TL_MODE_REORDER,
    TL_MODE_REPLAY,
    TL_MODE_COUNT
};

typedef struct tl_probe {
    stfs_gen_t    gen_x;
    stfs_gen_t    gen_y;
    stfs_seq_t    last_seq;
    stfs_seq_t    applied;
    stfs_seq_t    ignored;
    stfs_status_t rc_x;
    stfs_status_t rc_y;
} tl_probe_t;

/* 规范序：通知 seq=1 携带 {X6, Y6}；seq=2 携带 {X7}。
 * 五种注入方式只改"送达方式"，最终世代与缓存判定必须完全一致。
 *
 * **期望值不写字面量**（2026-11-12 假绿扫描 F2）：applied / ignored / last_seq / gen_x / gen_y
 * 全部由下面这张"输入日志表 + 批内容"按契约规则推出（见 `tl_expect_from_log()`）。
 * 改一条送达方式，期望值自动跟着变——不会再出现"改脚本、手改数字"这种手工同步。 */

#define TL_MAX_DELIVERIES 6u

typedef struct tl_delivery {
    stfs_seq_t seq;      /* 0 = 表尾（seq 契约上必须 >= 1） */
    uint32_t   batch;    /* 0 = batch1（2 个主体），1 = batch2（1 个主体） */
} tl_delivery_t;

static const tl_delivery_t k_log[TL_MODE_COUNT][TL_MAX_DELIVERIES] = {
    /* CANONICAL  */ { {1u, 0u}, {2u, 1u}, {0u, 0u}, {0u, 0u}, {0u, 0u}, {0u, 0u} },
    /* IDEMPOTENT */ { {1u, 0u}, {1u, 0u}, {2u, 1u}, {2u, 1u}, {0u, 0u}, {0u, 0u} },
    /* LOSSY      */ { {2u, 1u}, {0u, 0u}, {0u, 0u}, {0u, 0u}, {0u, 0u}, {0u, 0u} },
    /* REORDER    */ { {2u, 1u}, {1u, 0u}, {0u, 0u}, {0u, 0u}, {0u, 0u}, {0u, 0u} },
    /* REPLAY     */ { {1u, 0u}, {2u, 1u}, {1u, 0u}, {2u, 1u}, {0u, 0u}, {0u, 0u} }
};

/* 夹具：主体定义与批内容（五种注入共用同一份，避免"各写一套"漂移）。 */
typedef struct tl_fixture {
    stfs_subject_t x;
    stfs_subject_t y;
    stfs_subject_t batch1[2];
    stfs_subject_t batch2[1];
    stfs_gen_t     base;      /* 权威路径 bump 之后的世代 */
} tl_fixture_t;

static void tl_fixture_init(tl_fixture_t *f)
{
    f->x = subj((uint32_t)STFS_SUBJECT_FILE, 7u, 0u, 5u);
    f->y = subj((uint32_t)STFS_SUBJECT_FOLDER_LOG, 3u, 0u, 5u);
    f->batch1[0] = subj((uint32_t)STFS_SUBJECT_FILE, 7u, 0u, 6u);
    f->batch1[1] = subj((uint32_t)STFS_SUBJECT_FOLDER_LOG, 3u, 0u, 6u);
    f->batch2[0] = subj((uint32_t)STFS_SUBJECT_FILE, 7u, 0u, 7u);
    f->base = 6u;
}

static const stfs_subject_t *tl_batch_of(const tl_fixture_t *f, uint32_t batch)
{
    return (batch == 0u) ? f->batch1 : f->batch2;
}

static uint32_t tl_batch_len(uint32_t batch)
{
    return (batch == 0u) ? 2u : 1u;
}

static int run_scenario(const tl_fixture_t *f, int mode, tl_probe_t *out)
{
    stfs_tl_gen_map_t map;
    stfs_tl_cache_t   cache;
    stfs_subject_t    x = f->x;
    stfs_subject_t    y = f->y;
    uint64_t          dummy = 0u;
    uint32_t          i;
    int               bad = 0;

    bad += (stfs_tl_gen_map_init(&map) != STFS_OK);
    bad += (stfs_tl_cache_init(&cache) != STFS_OK);
    bad += (stfs_tl_gen_map_register(&map, &x) != STFS_OK);
    bad += (stfs_tl_gen_map_register(&map, &y) != STFS_OK);
    bad += (stfs_tl_cache_fill(&cache, &x, 5u, 0xAAu) != STFS_OK);
    bad += (stfs_tl_cache_fill(&cache, &y, 5u, 0xBBu) != STFS_OK);

    /* 权威路径：变更提交时就地推进世代（不经通知通道）。 */
    bad += (stfs_tl_gen_map_bump(&map, &x, f->base) != STFS_OK);
    bad += (stfs_tl_gen_map_bump(&map, &y, f->base) != STFS_OK);

    /* 送达：只按日志表投递，注入方式的差异全部在表里。 */
    for (i = 0u; i < TL_MAX_DELIVERIES && k_log[mode][i].seq != 0u; ++i) {
        bad += (notify(&map, k_log[mode][i].seq,
                       tl_batch_of(f, k_log[mode][i].batch),
                       tl_batch_len(k_log[mode][i].batch)) != STFS_OK);
    }

    out->rc_x = stfs_tl_cache_lookup(&cache, &map, &x, &dummy);
    out->rc_y = stfs_tl_cache_lookup(&cache, &map, &y, &dummy);
    out->last_seq = map.last_seq;
    out->applied = map.applied;
    out->ignored = map.ignored;
    bad += (stfs_tl_gen_map_current(&map, &x, &out->gen_x) != STFS_OK);
    bad += (stfs_tl_gen_map_current(&map, &y, &out->gen_y) != STFS_OK);
    return bad;
}

/* 由"输入日志 + 批内容"推期望。契约规则（不是实现细节）：
 *   · 序号严格前进的通知才被应用（applied++，last_seq 跟着走）；
 *   · 序号不前进（陈旧 / 重复 / 乱序 / 重放）整条忽略（ignored++）；
 *   · 世代按主体取最大值，且不低于权威路径 bump 后的基线。
 * 这一段**不读**实现里的计数器，只用日志表算——实现改了、日志没改，它不会跟着改。 */
static void tl_expect_from_log(const tl_delivery_t *log, const tl_fixture_t *f,
                               tl_probe_t *exp)
{
    stfs_seq_t last = 0u;
    uint32_t   i;

    exp->applied = 0u;
    exp->ignored = 0u;
    exp->gen_x = f->base;
    exp->gen_y = f->base;
    for (i = 0u; i < TL_MAX_DELIVERIES && log[i].seq != 0u; ++i) {
        const stfs_subject_t *b = tl_batch_of(f, log[i].batch);
        uint32_t              n = tl_batch_len(log[i].batch);
        uint32_t              k;

        if (log[i].seq <= last) {
            exp->ignored++;
            continue;
        }
        exp->applied++;
        last = log[i].seq;
        for (k = 0u; k < n; ++k) {
            if (b[k].kind == f->x.kind && b[k].a == f->x.a && b[k].gen > exp->gen_x) {
                exp->gen_x = b[k].gen;
            }
            if (b[k].kind == f->y.kind && b[k].a == f->y.a && b[k].gen > exp->gen_y) {
                exp->gen_y = b[k].gen;
            }
        }
    }
    exp->last_seq = last;
}

static void test_ac80_5(void)
{
    static const char *names[TL_MODE_COUNT] = {
        "canonical", "idempotent", "lossy", "reorder", "replay"
    };
    tl_fixture_t fx;
    tl_probe_t   probes[TL_MODE_COUNT];
    unsigned     before;
    int          bad_run = 0;
    int          i;

    printf("== AC-80.5：失效通知四性质（幂等 / 可丢失 / 可乱序 / 可重放） ==\n");

    tl_fixture_init(&fx);

    before = g_fails;
    for (i = 0; i < TL_MODE_COUNT; ++i) {
        tl_probe_t exp;
        unsigned   fails_here = g_fails;   /* 本行 PASS/FAIL 必须反映**本模式**的断言 */

        bad_run += run_scenario(&fx, i, &probes[i]);
        tl_expect_from_log(k_log[i], &fx, &exp);
        TL_EXPECT(probes[i].gen_x == exp.gen_x);
        TL_EXPECT(probes[i].gen_y == exp.gen_y);
        TL_EXPECT(probes[i].last_seq == exp.last_seq);
        TL_EXPECT(probes[i].rc_x == STFS_ERR_SUBJECT_STALE);
        TL_EXPECT(probes[i].rc_y == STFS_ERR_SUBJECT_STALE);
        printf("AC-80.5 %s (注入=%-10s gen_x=%llu gen_y=%llu last_seq=%llu "
               "applied=%llu ignored=%llu rc_x=%d rc_y=%d)\n",
               (g_fails == fails_here && bad_run == 0) ? "PASS" : "FAIL", names[i],
               (unsigned long long)probes[i].gen_x, (unsigned long long)probes[i].gen_y,
               (unsigned long long)probes[i].last_seq, (unsigned long long)probes[i].applied,
               (unsigned long long)probes[i].ignored,
               (int)probes[i].rc_x, (int)probes[i].rc_y);
    }

    /* 等价性：四种注入的最终世代 / 序号 / 缓存判定必须与规范序**逐项相同**。 */
    for (i = 1; i < TL_MODE_COUNT; ++i) {
        TL_EXPECT(probes[i].gen_x == probes[0].gen_x);
        TL_EXPECT(probes[i].gen_y == probes[0].gen_y);
        TL_EXPECT(probes[i].last_seq == probes[0].last_seq);
        TL_EXPECT(probes[i].rc_x == probes[0].rc_x);
        TL_EXPECT(probes[i].rc_y == probes[0].rc_y);
    }
    /* 计数器与输入日志逐项对账：applied = 序号前进的通知数、ignored = 序号不前进的通知数。
     * **不写 2/2/1/0/2 这种字面量**（F2）：改一条送达方式，期望值自动跟着变。 */
    for (i = 0; i < TL_MODE_COUNT; ++i) {
        tl_probe_t exp;

        tl_expect_from_log(k_log[i], &fx, &exp);
        TL_EXPECT(probes[i].applied == exp.applied && probes[i].ignored == exp.ignored);
    }

    tl_mark("AC-80.5", before,
            "四种注入与规范序等价（gen/seq/缓存判定逐项相同）；seq=1 丢失后 y 仍报陈旧");

    /* ---- 负对照：较新的序号携带**较旧的世代** ⇒ 世代不得回退 ---- */
    before = g_fails;
    {
        stfs_tl_gen_map_t map;
        stfs_subject_t    z = subj((uint32_t)STFS_SUBJECT_FILE, 7u, 0u, 5u);
        stfs_subject_t    hi[1];
        stfs_subject_t    lo[1];
        stfs_gen_t        gen = 0u;

        TL_EXPECT(stfs_tl_gen_map_init(&map) == STFS_OK);
        TL_EXPECT(stfs_tl_gen_map_register(&map, &z) == STFS_OK);
        hi[0] = subj((uint32_t)STFS_SUBJECT_FILE, 7u, 0u, 9u);
        lo[0] = subj((uint32_t)STFS_SUBJECT_FILE, 7u, 0u, 6u);
        TL_EXPECT(notify(&map, 1u, hi, 1u) == STFS_OK);   /* Z -> 9 */
        TL_EXPECT(notify(&map, 2u, lo, 1u) == STFS_OK);   /* 新序号 + 旧世代 */
        TL_EXPECT(stfs_tl_gen_map_current(&map, &z, &gen) == STFS_OK);
        /* 直接赋值式实现会得到 6 ⇒ 本断言就是它的牙。 */
        TL_EXPECT(gen == 9u);
    }
    tl_mark("AC-80.5", before,
            "negative control: 新序号携带旧世代 gen=9 未回退（直接赋值式会得到 6）");
}

/* ================================================================== */
/* AC-80.6  一次变更只失效它触及的主体                                 */
/* ================================================================== */

/* ==========================================================================
 * 2026-12-14：公共入参的 `struct_size` 闸门改**加性**（>= 下限）—— 80 侧 1 处
 *   `stfs_subject_invalidate_options_t`：本层读 subject_count / since_seq / subjects
 *   ⇒ 下限 = subjects 末端（32 == sizeof）；加性只体现"更长照收"这一半。
 * 三段：① = 下限仍能过且真的落定；② 下限−4 仍拒（且不读 subjects 指针）；
 *       ③ sizeof+8 + 尾部毒饵照收。改回 != sizeof ⇒ ③ 红。
 * ========================================================================== */
static void test_opts_additive_min(void)
{
    stfs_tl_gen_map_t map;
    stfs_subject_t s = subj((uint32_t)STFS_SUBJECT_FILE, 7u, 0u, 5u);
    stfs_subject_invalidate_options_t o;
    union {
        stfs_subject_invalidate_options_t o;
        uint8_t raw[sizeof(stfs_subject_invalidate_options_t) + 8u];
    } uo;
    const uint32_t min_b =
        (uint32_t)(offsetof(stfs_subject_invalidate_options_t, subjects) +
                   sizeof(((stfs_subject_invalidate_options_t *)0)->subjects));
    stfs_status_t rc_base;
    unsigned before = g_fails;
    uint64_t applied0;

    printf("== 2026-12-14 公共入参的加性尺寸下限（invalidate options）==\n");
    TL_EXPECT(min_b == (uint32_t)sizeof(stfs_subject_invalidate_options_t));
    TL_EXPECT(stfs_tl_gen_map_init(&map) == STFS_OK);

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.subject_count = 1u;
    o.since_seq = 1u;
    o.subjects = &s;
    rc_base = stfs_tl_subject_invalidate(&map, &o);
    TL_EXPECT(rc_base == STFS_OK);
    applied0 = map.applied;

    /* ① 旧写法（= 下限 == sizeof）⇒ 仍能过，且**真的落定**（applied 前进） */
    o.since_seq = 2u;
    TL_EXPECT(stfs_tl_subject_invalidate(&map, &o) == rc_base);
    TL_EXPECT(map.applied == applied0 + 1u);

    /* ② 截断（下限-4 = 28：subjects 的上半截落在声明之外）⇒ 仍拒；
     *    subject_count 归零 ⇒ 不被拒的话会走完并返回 OK（判别力在此）；
     *    边界毒饵（指针上半截）若被读也不会被解引用。 */
    o.struct_size = min_b - 4u;
    o.subject_count = 0u;
    o.since_seq = 3u;
    *(uint32_t *)(void *)((uint8_t *)&o + (min_b - 4u)) = 0xDEADBEEFu;
    TL_EXPECT(stfs_tl_subject_invalidate(&map, &o) == STFS_ERR_STRUCT_SIZE_INVALID);
    TL_EXPECT(map.applied == applied0 + 1u);
    o.subjects = &s;
    o.subject_count = 1u;

    /* ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红） */
    memset(&uo, 0, sizeof(uo));
    uo.o.subject_count = 1u;
    uo.o.since_seq = 4u;
    uo.o.subjects = &s;
    uo.o.struct_size = (uint32_t)sizeof(stfs_subject_invalidate_options_t) + 8u;
    *(uint32_t *)(void *)(uo.raw + sizeof(stfs_subject_invalidate_options_t)) = 0xDEADBEEFu;
    TL_EXPECT(stfs_tl_subject_invalidate(&map, &uo.o) == rc_base);
    TL_EXPECT(map.applied == applied0 + 2u);

    tl_mark("2026-12-14 opts-min", before,
            "① 下限照收 / ② 下限−4 仍拒且边界指针不被读 / ③ 更长+毒饵照收");
}

static void test_ac80_6(void)
{
    stfs_tl_gen_map_t map;
    stfs_tl_cache_t   cache;
    stfs_subject_t    a = subj((uint32_t)STFS_SUBJECT_FILE, 7u, 0u, 5u);
    stfs_subject_t    b = subj((uint32_t)STFS_SUBJECT_FOLDER_LOG, 3u, 0u, 5u);
    stfs_subject_t    c = subj((uint32_t)STFS_SUBJECT_EXTENT, 100u, 4u, 5u);
    uint64_t          vb = 0u;
    uint64_t          vc = 0u;
    stfs_gen_t        gb = 0u;
    stfs_gen_t        gc = 0u;
    unsigned          before;

    printf("== AC-80.6：精确失效（只失效变更触及的主体） ==\n");

    /* ---- 正例 ---- */
    before = g_fails;
    TL_EXPECT(stfs_tl_gen_map_init(&map) == STFS_OK);
    TL_EXPECT(stfs_tl_cache_init(&cache) == STFS_OK);
    TL_EXPECT(stfs_tl_gen_map_register(&map, &a) == STFS_OK);
    TL_EXPECT(stfs_tl_gen_map_register(&map, &b) == STFS_OK);
    TL_EXPECT(stfs_tl_gen_map_register(&map, &c) == STFS_OK);
    TL_EXPECT(stfs_tl_cache_fill(&cache, &a, 5u, 0xA1u) == STFS_OK);
    TL_EXPECT(stfs_tl_cache_fill(&cache, &b, 5u, 0xB1u) == STFS_OK);
    TL_EXPECT(stfs_tl_cache_fill(&cache, &c, 5u, 0xC1u) == STFS_OK);
    TL_EXPECT(cache.count == 3u);

    /* 一次变更：**只**触及 a。 */
    TL_EXPECT(stfs_tl_gen_map_bump(&map, &a, 6u) == STFS_OK);

    TL_EXPECT(stfs_tl_cache_lookup(&cache, &map, &a, &vb) == STFS_ERR_SUBJECT_STALE);
    TL_EXPECT(stfs_tl_cache_lookup(&cache, &map, &b, &vb) == STFS_OK);
    TL_EXPECT(vb == 0xB1u);
    TL_EXPECT(stfs_tl_cache_lookup(&cache, &map, &c, &vc) == STFS_OK);
    TL_EXPECT(vc == 0xC1u);

    /* 未被触及的主体的世代必须原封不动。 */
    TL_EXPECT(stfs_tl_gen_map_current(&map, &b, &gb) == STFS_OK);
    TL_EXPECT(stfs_tl_gen_map_current(&map, &c, &gc) == STFS_OK);
    TL_EXPECT(gb == 5u);
    TL_EXPECT(gc == 5u);

    /* 只有 a 的条目被丢弃：全局失效会让 count 掉到 0。 */
    TL_EXPECT(cache.count == 2u);

    tl_mark("AC-80.6", before,
            "变更只触及 a：a 陈旧 -110；b/c 仍命中且 gen=5；cache.count 3->2（非 0）");

    /* ---- 负对照：第二次变更只触及 b，c 必须毫发无伤 ---- */
    before = g_fails;
    {
        uint64_t  vc2 = 0u;
        stfs_gen_t gc2 = 0u;

        TL_EXPECT(stfs_tl_gen_map_bump(&map, &b, 6u) == STFS_OK);
        TL_EXPECT(stfs_tl_cache_lookup(&cache, &map, &b, &vb) == STFS_ERR_SUBJECT_STALE);
        TL_EXPECT(stfs_tl_cache_lookup(&cache, &map, &c, &vc2) == STFS_OK);
        TL_EXPECT(vc2 == 0xC1u);
        TL_EXPECT(stfs_tl_gen_map_current(&map, &c, &gc2) == STFS_OK);
        TL_EXPECT(gc2 == 5u);
        /* 全局失效（清空缓存 / 全体递增）会在此得到 0 或让 c 误判 miss。 */
        TL_EXPECT(cache.count == 1u);
    }
    tl_mark("AC-80.6", before,
            "negative control: 第二次变更只触及 b，c 仍命中且 gen=5、cache.count=1（全局失效会误判 miss）");
}

/* 2026-12-30：同一批里重复的未知主体只占一个槽；map 只剩 1 槽时 2 条重复未知
 *   不得把 absent 数成 2 而误报 BUFFER_TOO_SMALL（旧实现按逐条计数）。 */
static void test_invalidate_duplicate_unknown(void)
{
    stfs_tl_gen_map_t map;
    stfs_subject_t fill;
    stfs_subject_t dup_s;
    stfs_subject_t arr[2];
    stfs_subject_invalidate_options_t o;
    uint32_t i;
    unsigned before = g_fails;

    printf("== 2026-12-30 无效通知：重复未知主体不重复计容量 ==\n");
    TL_EXPECT(stfs_tl_gen_map_init(&map) == STFS_OK);
    for (i = 0u; i < STFS_TL_GEN_MAP_SLOTS - 1u; i++) {
        fill = subj((uint32_t)STFS_SUBJECT_FILE, (uint64_t)(100u + i), 0u, 5u);
        TL_EXPECT(stfs_tl_gen_map_register(&map, &fill) == STFS_OK);
    }
    TL_EXPECT(map.count == STFS_TL_GEN_MAP_SLOTS - 1u);
    dup_s = subj((uint32_t)STFS_SUBJECT_FILE, 9001u, 0u, 7u);
    arr[0] = dup_s;
    arr[1] = dup_s;
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.subject_count = 2u;
    o.since_seq = 1u;
    o.subjects = arr;
    TL_EXPECT(stfs_tl_subject_invalidate(&map, &o) == STFS_OK);
    TL_EXPECT(map.count == STFS_TL_GEN_MAP_SLOTS);
    tl_mark("2026-12-30 dup-unknown", before,
            "剩 1 槽 + 2 条重复未知主体 ⇒ 去重计 1 槽，整批 OK 且只新增 1 槽");
}

/* ================================================================== */
/* AC-80.5 附：空批（subject_count == 0）合法                            */
/* ================================================================== */
/*
 * 裁定（Lead 2026-11-12）：**空批 = 「截至 since_seq 无变化」**，与契约「通知幂等、
 * 可丢失、可乱序、可重放」一致 ⇒ 必须 `STFS_OK`、`last_seq` 前进、`applied` 按契约加，
 * 且**不凭空创建主体槽**。
 *
 * 为什么单独钉一条：这个语义原先**零覆盖**，而 05 侧曾自作主张对它返 `INVALID_ARG`
 * ——「本层比提供者更严」就是第二套语义。谁改回去，这条立刻红。
 */
static void test_ac80_5_empty_batch(void)
{
    stfs_tl_gen_map_t map;
    unsigned          before;

    printf("== AC-80.5 附：空批（subject_count == 0）合法 ==\n");

    before = g_fails;
    TL_EXPECT(stfs_tl_gen_map_init(&map) == STFS_OK);

    /* 空批：subjects == NULL 且 count == 0 —— 不是用法错误。 */
    TL_EXPECT(notify(&map, 1u, NULL, 0u) == STFS_OK);
    TL_EXPECT(map.last_seq == 1u);
    TL_EXPECT(map.applied == 1u);
    TL_EXPECT(map.ignored == 0u);
    /* 空批不碰主体表：不凭空建槽（否则 64 个槽会被"无变化通知"吃掉）。 */
    TL_EXPECT(map.count == 0u);

    /* 重复空批：幂等（序号不前进 ⇒ 整条忽略，与带主体的通知同一规则）。 */
    TL_EXPECT(notify(&map, 1u, NULL, 0u) == STFS_OK);
    TL_EXPECT(map.applied == 1u && map.ignored == 1u);

    /* 序号继续前进：last_seq 单调不减。 */
    TL_EXPECT(notify(&map, 2u, NULL, 0u) == STFS_OK);
    TL_EXPECT(map.last_seq == 2u && map.applied == 2u);

    tl_mark("AC-80.5", before,
            "空批合法：OK + last_seq 前进 + applied 加 + 不建槽；重复空批幂等 ignored++");
}

/* 批 80-B：数据面 ring（AC-80.7 / .9 / .10）——实现在 `test/test_ring.c`。
 * 框架硬约定：**全包只能有一个 main**，故新用例一律以具名入口挂到这里。 */
extern int stfs_run_ring_tests(void);

/* 批 80-C：热路径 + 提交闸门（AC-80.1 / .2 / .3 / .13）——实现在 `test/test_hotpath.c`。 */
extern int stfs_run_hotpath_tests(void);

/* 批 W3：父日志条目同簇布局对齐（AC-80.12）——实现在 `test/test_layout_align.c`。 */
extern int stfs_run_layout_align_tests(void);

/* 批 E5-补：卷级缓存实例（装配面）——实现在 `test/test_bind.c`。 */
extern int stfs_run_bind_tests(void);

int main(void)
{
    int rc;
    int rc_hp;
    int rc_la;
    int rc_bd;

    printf("==== 包 80 批 80-A：缓存一致性最小闭环（AC-80.4 / AC-80.5 / AC-80.6） ====\n");

    test_ac80_4();
    test_ac80_5();
    test_ac80_5_empty_batch();
    test_ac80_6();
    test_opts_additive_min();   /* 2026-12-14：公共入参的加性尺寸下限 */
    test_invalidate_duplicate_unknown();   /* 2026-12-30：重复未知主体容量去重 */

    printf("== 包 80 批 80-A 汇总：断言 %u 项，通过 %u，失败 %u ==\n",
           g_asserts, g_asserts - g_fails, g_fails);

    /* ---- 批 80-B：数据面 ring ---- */
    rc = stfs_run_ring_tests();
    if (rc != 0) {
        printf("  FAIL 批 80-B（ring）用例未全通过\n");
    }

    /* ---- 批 80-C：热路径 + 提交闸门 ---- */
    rc_hp = stfs_run_hotpath_tests();
    if (rc_hp != 0) {
        printf("  FAIL 批 80-C（热路径）用例未全通过\n");
    }

    /* ---- 批 W3：父日志条目同簇布局对齐（AC-80.12） ---- */
    rc_la = stfs_run_layout_align_tests();
    if (rc_la != 0) {
        printf("  FAIL 批 W3（同簇布局对齐）用例未全通过\n");
    }

    /* ---- 批 E5-补：卷级缓存实例（装配面） ---- */
    rc_bd = stfs_run_bind_tests();
    if (rc_bd != 0) {
        printf("  FAIL 批 E5-补（卷级实例）用例未全通过\n");
    }

    return (g_fails == 0u && rc == 0 && rc_hp == 0 && rc_la == 0 && rc_bd == 0) ? 0 : 1;
}
