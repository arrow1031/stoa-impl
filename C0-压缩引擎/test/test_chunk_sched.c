/*
 * test_chunk_sched.c — 空闲作业调度器独立测试（含变异自证）
 * ============================================================================
 * 判据：
 *   test_csg_default_off   默认关：enabled=0 ⇒ 一个 tick 都不放行（pages_granted=0）
 *   test_csg_media_gate    只在机械盘跑：media_rotational=0 ⇒ SKIP_NOT_ROTATIONAL
 *   test_csg_idle_gate     只在空闲时跑：前台 I/O 后 < idle_window_ms ⇒ SKIP_BUSY；静默够久才 RUN
 *   test_csg_budget        每次 ≤ budget_pages_per_tick、每 ≥ tick_interval_ms 一次、总预算封顶、没活跳过
 * 变异（必须红）：
 *   STFS_CSG_MUT_IGNORE_MEDIA ⇒ test_csg_media_gate
 *   STFS_CSG_MUT_IGNORE_IDLE  ⇒ test_csg_idle_gate
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_sched_internal.h"

#include <stdio.h>

static int g_checks = 0;
static int g_fail_total = 0;
static int g_fail_cur = 0;
static const char *g_test_name = "";

static void test_begin(const char *name)
{
    g_test_name = name;
    g_fail_cur = 0;
}

static void check(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        g_fail_cur++;
        g_fail_total++;
        printf("FAIL %s: %s\n", g_test_name, what);
    }
}

static void checku(uint32_t got, uint32_t want, const char *what)
{
    g_checks++;
    if (got != want) {
        g_fail_cur++;
        g_fail_total++;
        printf("FAIL %s: %s (got %u want %u)\n", g_test_name, what,
               (unsigned)got, (unsigned)want);
    }
}

static void cfg_favourable(stfs_csg_config_t *cfg)
{
    stfs_csg_defaults(cfg);
    cfg->enabled = 1u;
    cfg->media_rotational = 1u;
    cfg->idle_window_ms = 0u;
    cfg->tick_interval_ms = 0u;
    cfg->budget_pages_per_tick = 16u;
    cfg->max_pages_total = 0u;
}

static void test_csg_default_off(void)
{
    stfs_csg_config_t cfg;
    stfs_csg_stats_t st;
    stfs_csg_env_t env;
    stfs_csg_decision_t d;
    uint32_t i;
    uint32_t code = 0u;

    test_begin("test_csg_default_off");
    stfs_csg_defaults(&cfg);
    checku(cfg.enabled, 0u, "defaults must be default-off (enabled = 0)");
    checku(cfg.media_rotational, 0u, "defaults must not assume rotational (must be proven)");
    checku(cfg.idle_window_ms, STFS_CSG_DEFAULT_IDLE_WINDOW_MS, "default idle window");
    checku(cfg.tick_interval_ms, STFS_CSG_DEFAULT_TICK_INTERVAL_MS, "default tick interval");
    checku(cfg.budget_pages_per_tick, STFS_CSG_DEFAULT_BUDGET_PAGES, "default budget pages");
    checku(cfg.struct_size, (uint32_t)sizeof(cfg), "struct_size");

    stfs_csg_init(&st);
    /* 其它条件全给到最好（机械盘、空闲、有活），只要开关是默认 0 就一页不放。 */
    cfg.media_rotational = 1u;
    for (i = 0u; i < 5u; i++) {
        env.foreground_ops = 0u;
        env.queue_pages = 100u;
        env.now_ms = 10000ull + (uint64_t)i * 100ull;
        d.pages = 777u;
        code = stfs_csg_tick(&st, &cfg, &env, &d);
        checku(code, STFS_CSG_SKIP_DISABLED, "default-off tick must be SKIP_DISABLED");
        checku(d.pages, 0u, "default-off grants zero pages");
    }
    checku(st.ticks, 5u, "ticks counted");
    checku(st.permitted_ticks, 0u, "no permitted tick while disabled");
    checku(st.pages_granted, 0u, "no pages granted while disabled");
    checku(st.bytes_granted == 0ull ? 0u : 1u, 0u, "no bytes granted while disabled");
    checku(st.skipped[STFS_CSG_SKIP_DISABLED], 5u, "skip counter DISABLED");
    check(st.skipped[STFS_CSG_SKIP_BUSY] == 0u && st.skipped[STFS_CSG_SKIP_NOT_ROTATIONAL] == 0u,
          "disabled must not be counted under other gates");
    check((stfs_csg_reason_name(STFS_CSG_SKIP_DISABLED)[0] == 'S'), "reason name");
}

static void test_csg_media_gate(void)
{
    stfs_csg_config_t cfg;
    stfs_csg_stats_t st;
    stfs_csg_env_t env;
    stfs_csg_decision_t d;
    uint32_t code;

    test_begin("test_csg_media_gate");
    cfg_favourable(&cfg);
    cfg.media_rotational = 0u;   /* SSD / 未知介质：不压 */
    stfs_csg_init(&st);
    env.foreground_ops = 0u;
    env.queue_pages = 10u;
    env.now_ms = 1000ull;
    d.pages = 5u;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_SKIP_NOT_ROTATIONAL, "non-rotational media must be skipped");
    checku(d.pages, 0u, "non-rotational grants zero pages");
    checku(st.permitted_ticks, 0u, "non-rotational: no permitted tick");
    checku(st.skipped[STFS_CSG_SKIP_NOT_ROTATIONAL], 1u, "skip counter NOT_ROTATIONAL");

    /* 机械盘 ⇒ 放行（正对照，证明不是「永远不放」）。 */
    cfg.media_rotational = 1u;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_RUN, "rotational media must be permitted when idle");
    checku(d.pages, 10u, "grants min(budget 16, queue 10) = 10");
    checku(st.permitted_ticks, 1u, "one permitted tick");
    checku(st.pages_granted, 10u, "pages granted");
    check(st.bytes_granted == 10ull * STFS_CSG_PAGE_BYTES, "bytes granted = pages * 4 KiB");
}

static void test_csg_idle_gate(void)
{
    stfs_csg_config_t cfg;
    stfs_csg_stats_t st;
    stfs_csg_env_t env;
    stfs_csg_decision_t d;
    uint32_t code;

    test_begin("test_csg_idle_gate");
    cfg_favourable(&cfg);
    cfg.idle_window_ms = 2000u;
    stfs_csg_init(&st);
    env.queue_pages = 100u;

    /* t=0：首次采样（还没静默够）⇒ 忙。 */
    env.foreground_ops = 0u; env.now_ms = 0ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_SKIP_BUSY, "first sample is busy (idle window not elapsed)");
    checku(d.pages, 0u, "busy grants zero pages");
    /* t=500：前台刚干过活 ⇒ 重新起算。 */
    env.foreground_ops = 1u; env.now_ms = 500ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_SKIP_BUSY, "foreground activity restarts idle window");
    /* t=2499：距上次前台活动 1999 ms < 2000 ⇒ 仍忙。 */
    env.now_ms = 2499ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_SKIP_BUSY, "1999 ms idle is still busy (window 2000)");
    /* t=2500：静默满 2000 ms ⇒ 放行。 */
    env.now_ms = 2500ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_RUN, "idle for full window => RUN");
    checku(d.pages, 16u, "budget pages granted");
    /* t=2600：前台又动了一下 ⇒ 再忙。 */
    env.foreground_ops = 2u; env.now_ms = 2600ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_SKIP_BUSY, "new foreground activity => busy again");
    checku(st.skipped[STFS_CSG_SKIP_BUSY], 4u, "busy skip count");
    checku(st.permitted_ticks, 1u, "one permitted tick only");
    checku(st.pages_granted, 16u, "only the idle tick granted pages");
}

static void test_csg_budget(void)
{
    stfs_csg_config_t cfg;
    stfs_csg_stats_t st;
    stfs_csg_env_t env;
    stfs_csg_decision_t d;
    uint32_t code;

    test_begin("test_csg_budget");
    cfg_favourable(&cfg);
    cfg.tick_interval_ms = 100u;
    cfg.budget_pages_per_tick = 8u;
    cfg.max_pages_total = 20u;
    stfs_csg_init(&st);
    env.foreground_ops = 0u;
    env.queue_pages = 50u;

    env.now_ms = 0ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_RUN, "first tick runs");
    checku(d.pages, 8u, "first grant = budget 8");
    env.now_ms = 50ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_SKIP_INTERVAL, "within tick_interval_ms => SKIP_INTERVAL");
    checku(d.pages, 0u, "interval skip grants zero pages");
    env.now_ms = 100ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_RUN, "after interval runs");
    checku(d.pages, 8u, "second grant = 8");
    env.now_ms = 200ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_RUN, "third tick runs");
    checku(d.pages, 4u, "third grant capped by max_pages_total (20-16=4)");
    env.now_ms = 300ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_SKIP_BUDGET, "total budget exhausted => SKIP_BUDGET");
    checku(st.pages_granted, 20u, "total pages granted == max_pages_total");
    checku(st.permitted_ticks, 3u, "three permitted ticks");

    /* 队列比预算小 ⇒ 按队列给；队列空 ⇒ SKIP_NO_WORK；两个独立状态互不干扰。 */
    {
        stfs_csg_stats_t a;
        stfs_csg_stats_t b;
        stfs_csg_config_t c2;
        stfs_csg_env_t e2;
        cfg_favourable(&c2);
        stfs_csg_init(&a);
        stfs_csg_init(&b);
        e2.foreground_ops = 0u; e2.queue_pages = 3u; e2.now_ms = 1000ull;
        code = stfs_csg_tick(&a, &c2, &e2, &d);
        checku(code, STFS_CSG_RUN, "short queue runs");
        checku(d.pages, 3u, "grant = min(budget 16, queue 3) = 3");
        e2.queue_pages = 0u; e2.now_ms = 1100ull;
        code = stfs_csg_tick(&b, &c2, &e2, &d);
        checku(code, STFS_CSG_SKIP_NO_WORK, "empty queue => SKIP_NO_WORK");
        checku(b.skipped[STFS_CSG_SKIP_NO_WORK], 1u, "NO_WORK skip count (state b only)");
        checku(a.skipped[STFS_CSG_SKIP_NO_WORK], 0u, "state a unaffected by state b");
        checku(a.pages_granted, 3u, "state a unaffected (pages)");
        code = stfs_csg_tick(&a, &c2, &e2, &d);
        checku(code, STFS_CSG_SKIP_NO_WORK, "same state a now empty queue");
    }
    /* budget=0 的退化配置：不放行（SKIP_BUDGET），不许除零/越界。 */
    cfg_favourable(&cfg);
    cfg.budget_pages_per_tick = 0u;
    stfs_csg_init(&st);
    env.queue_pages = 10u; env.now_ms = 0ull;
    code = stfs_csg_tick(&st, &cfg, &env, &d);
    checku(code, STFS_CSG_SKIP_BUDGET, "zero budget => SKIP_BUDGET (no infinite/zero grant)");
    checku(d.pages, 0u, "zero budget grants zero pages");
}

int main(void)
{
    test_csg_default_off();
    test_csg_media_gate();
    test_csg_idle_gate();
    test_csg_budget();
    printf("SUMMARY checks=%d failed=%d\n", g_checks, g_fail_total);
    return (g_fail_total == 0) ? 0 : 1;
}
