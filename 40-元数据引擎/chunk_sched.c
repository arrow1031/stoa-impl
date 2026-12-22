/*
 * chunk_sched.c — 空闲作业调度器实现（freestanding；纯判定，无 I/O、无分配、无全局状态）
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_sched_internal.h"

static void csg_skip(stfs_csg_stats_t *st, uint32_t code, stfs_csg_decision_t *out)
{
    if (code < STFS_CSG_SKIP_COUNT) {
        st->skipped[code]++;
    }
    if (out != 0) {
        out->pages = 0u;
    }
}

void stfs_csg_defaults(stfs_csg_config_t *cfg)
{
    if (cfg == 0) {
        return;
    }
    cfg->struct_size = (uint32_t)sizeof(*cfg);
    cfg->enabled = 0u;                 /* 默认关：没开 = 与没有调度器逐项相同 */
    cfg->media_rotational = 0u;        /* 未证明是机械盘 ⇒ 不压 */
    cfg->idle_window_ms = STFS_CSG_DEFAULT_IDLE_WINDOW_MS;
    cfg->tick_interval_ms = STFS_CSG_DEFAULT_TICK_INTERVAL_MS;
    cfg->budget_pages_per_tick = STFS_CSG_DEFAULT_BUDGET_PAGES;
    cfg->max_pages_total = 0u;
}

void stfs_csg_init(stfs_csg_stats_t *st)
{
    uint32_t i;

    if (st == 0) {
        return;
    }
    st->ticks = 0u;
    st->permitted_ticks = 0u;
    for (i = 0u; i < STFS_CSG_SKIP_COUNT; i++) {
        st->skipped[i] = 0u;
    }
    st->pages_granted = 0u;
    st->bytes_granted = 0ull;
    st->pages_total = 0u;
    st->have_fg = 0u;
    st->last_fg_ops = 0u;
    st->last_fg_ms = 0ull;
    st->have_run = 0u;
    st->last_run_ms = 0ull;
}

uint32_t stfs_csg_tick(stfs_csg_stats_t *st, const stfs_csg_config_t *cfg,
                       const stfs_csg_env_t *env, stfs_csg_decision_t *out)
{
    uint32_t pages;
    uint32_t budget;

    if (out != 0) {
        out->pages = 0u;
    }
    if (st == 0 || cfg == 0 || env == 0) {
        return STFS_CSG_SKIP_DISABLED;
    }
    st->ticks++;

    /* ① 开关：默认关；关 = 什么都不做（不跟踪、不计数到别的门）。 */
    if (cfg->enabled == 0u) {
        csg_skip(st, STFS_CSG_SKIP_DISABLED, out);
        return STFS_CSG_SKIP_DISABLED;
    }

    /* ② 只针对机械盘（人类原话）。 */
#if STFS_CSG_MUT_IGNORE_MEDIA
    /* 变异负对照：忽略机械盘门。 */
#else
    if (cfg->media_rotational == 0u) {
        csg_skip(st, STFS_CSG_SKIP_NOT_ROTATIONAL, out);
        return STFS_CSG_SKIP_NOT_ROTATIONAL;
    }
#endif

    /* ③ 没活不排。 */
    if (env->queue_pages == 0u) {
        csg_skip(st, STFS_CSG_SKIP_NO_WORK, out);
        return STFS_CSG_SKIP_NO_WORK;
    }

    /* 前台活动跟踪：计数变了 = 刚刚前台有事 ⇒ 重新起算静默窗口。 */
    if (st->have_fg == 0u) {
        st->have_fg = 1u;
        st->last_fg_ops = env->foreground_ops;
        st->last_fg_ms = env->now_ms;
    } else if (env->foreground_ops != st->last_fg_ops) {
        st->last_fg_ops = env->foreground_ops;
        st->last_fg_ms = env->now_ms;
    }

    /* ④ 空闲门：距最后一次前台 I/O 不足 idle_window_ms ⇒ 忙，跳过。 */
#if STFS_CSG_MUT_IGNORE_IDLE
    /* 变异负对照：忽略空闲门。 */
#else
    if (cfg->idle_window_ms > 0u &&
        (env->now_ms - st->last_fg_ms) < (uint64_t)cfg->idle_window_ms) {
        csg_skip(st, STFS_CSG_SKIP_BUSY, out);
        return STFS_CSG_SKIP_BUSY;
    }
#endif

    /* ⑤ 总预算：用尽即停（本作业不再压）。 */
    if (cfg->max_pages_total > 0u && st->pages_total >= cfg->max_pages_total) {
        csg_skip(st, STFS_CSG_SKIP_BUDGET, out);
        return STFS_CSG_SKIP_BUDGET;
    }

    /* ⑥ 限速：两次放行之间至少 tick_interval_ms（只在真的放行时推进）。 */
    if (cfg->tick_interval_ms > 0u && st->have_run != 0u &&
        (env->now_ms - st->last_run_ms) < (uint64_t)cfg->tick_interval_ms) {
        csg_skip(st, STFS_CSG_SKIP_INTERVAL, out);
        return STFS_CSG_SKIP_INTERVAL;
    }

    /* RUN：授权 pages = min(每次预算, 队列剩余, 总预算剩余)。 */
    budget = cfg->budget_pages_per_tick;
    pages = (env->queue_pages < budget) ? env->queue_pages : budget;
    if (cfg->max_pages_total > 0u) {
        uint32_t left = cfg->max_pages_total - st->pages_total;
        if (left < pages) {
            pages = left;
        }
    }
    if (pages == 0u) {
        csg_skip(st, STFS_CSG_SKIP_BUDGET, out);
        return STFS_CSG_SKIP_BUDGET;
    }
    st->permitted_ticks++;
    st->pages_granted += pages;
    st->bytes_granted += (uint64_t)pages * (uint64_t)STFS_CSG_PAGE_BYTES;
    st->pages_total += pages;
    st->have_run = 1u;
    st->last_run_ms = env->now_ms;
    if (out != 0) {
        out->pages = pages;
    }
    return STFS_CSG_RUN;
}

const char *stfs_csg_reason_name(uint32_t code)
{
    switch (code) {
    case STFS_CSG_RUN: return "RUN";
    case STFS_CSG_SKIP_DISABLED: return "SKIP_DISABLED";
    case STFS_CSG_SKIP_NOT_ROTATIONAL: return "SKIP_NOT_ROTATIONAL";
    case STFS_CSG_SKIP_NO_WORK: return "SKIP_NO_WORK";
    case STFS_CSG_SKIP_BUSY: return "SKIP_BUSY";
    case STFS_CSG_SKIP_BUDGET: return "SKIP_BUDGET";
    case STFS_CSG_SKIP_INTERVAL: return "SKIP_INTERVAL";
    default: return "UNKNOWN";
    }
}
