/*
 * chunk_sched_internal.h — v4 压缩卷的**空闲作业调度器**（纯判定：不建线程、不发 I/O、不压缩）
 * ============================================================================
 * 形状（人类 P1 原话 / Lead 裁定 2026-12-16）：「压缩 = 空闲作业 + 用户批准移交；只针对机械盘；
 * 不做透明压缩」。本模块只回答一个问题：**这一次 worker tick，要不要放行压缩、放行多少**。
 *   · 不建线程：tick 由调用方既有 worker 周期调用（驱动侧形态同 windows-driver/stfs_win.c 的
 *     StfsWinRecycleTick —— D39 worker 每轮调一次；探针 tools/ch_probe 用调用方周期驱动）；
 *   · 不分配、不读盘、不压缩：执行者是调用方（-> chunk_write.c）。
 *
 * 闸门（顺序固定；任一不过 ⇒ 本轮跳过一次一页都不压）：
 *   ① enabled == 0                     ⇒ SKIP_DISABLED       （**默认 0**：没开就什么都不做）
 *   ② media_rotational == 0             ⇒ SKIP_NOT_ROTATIONAL（SSD 不压）
 *   ③ queue_pages == 0                  ⇒ SKIP_NO_WORK
 *   ④ 距上次前台 I/O < idle_window_ms    ⇒ SKIP_BUSY
 *   ⑤ max_pages_total 已用尽            ⇒ SKIP_BUDGET
 *   ⑥ 距上次放行 < tick_interval_ms      ⇒ SKIP_INTERVAL
 *   否则 RUN：本次最多授权 budget_pages_per_tick 页（4 KiB/页）。
 *
 * 为什么这样能「前台吞吐下降 ≤5%」：放行是两个乘数的乘积 —— 每次 ≤ budget_pages_per_tick 页、
 *   每 ≥ tick_interval_ms 才一次 ⇒ 后台占空比有硬上界；再加空闲门，前台真在写时根本不排活。
 *   读数见 tools/ch_probe sched-bench（关/开/预算三档前后对照）。
 *
 * 变异负对照（默认 0；仅测试变异自证用，禁止在交付构建里置 1）：
 *   STFS_CSG_MUT_IGNORE_MEDIA  忽略机械盘门（SSD 也放行）⇒ test_csg_media_gate 必红
 *   STFS_CSG_MUT_IGNORE_IDLE   忽略空闲门（忙时也放行）⇒ test_csg_idle_gate 必红
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_CHUNK_SCHED_H
#define STFS_CHUNK_SCHED_H

#include <stddef.h>
#include <stdint.h>

/* 判定码 */
#define STFS_CSG_RUN                  0u
#define STFS_CSG_SKIP_DISABLED        1u
#define STFS_CSG_SKIP_NOT_ROTATIONAL  2u
#define STFS_CSG_SKIP_NO_WORK         3u
#define STFS_CSG_SKIP_BUSY            4u
#define STFS_CSG_SKIP_BUDGET          5u
#define STFS_CSG_SKIP_INTERVAL        6u
#define STFS_CSG_SKIP_COUNT           7u

/* 变异负对照（默认 0）。 */
#ifndef STFS_CSG_MUT_IGNORE_MEDIA
#define STFS_CSG_MUT_IGNORE_MEDIA 0
#endif
#ifndef STFS_CSG_MUT_IGNORE_IDLE
#define STFS_CSG_MUT_IGNORE_IDLE 0
#endif

#define STFS_CSG_DEFAULT_IDLE_WINDOW_MS   2000u
#define STFS_CSG_DEFAULT_TICK_INTERVAL_MS 100u
#define STFS_CSG_DEFAULT_BUDGET_PAGES     16u
#define STFS_CSG_PAGE_BYTES               4096u

/* 调度配置（由调用方/配置面填；stfs_csg_defaults 给缺省，enabled 恒 0）。 */
typedef struct {
    uint32_t struct_size;
    uint32_t enabled;               /* 开关：**默认 0**（关 = 与没有本模块完全一样） */
    uint32_t media_rotational;      /* 1 = 机械盘；调用方从设备能力取（不是猜） */
    uint32_t idle_window_ms;        /* 前台最后一次 I/O 之后需静默多久才许开跑；0 = 不设空闲门 */
    uint32_t tick_interval_ms;      /* 两次放行之间最小间隔；0 = 不限 */
    uint32_t budget_pages_per_tick; /* 每次放行最多授权页数（4 KiB/页） */
    uint32_t max_pages_total;       /* 单次作业总预算；0 = 不限 */
} stfs_csg_config_t;

/* 调度状态/读数（调用方持有，每卷一份；stfs_csg_init 清零）。 */
typedef struct {
    uint32_t ticks;
    uint32_t permitted_ticks;
    uint32_t skipped[STFS_CSG_SKIP_COUNT];
    uint32_t pages_granted;
    uint64_t bytes_granted;
    uint32_t pages_total;
    /* 内部：前台活动跟踪 */
    uint32_t have_fg;
    uint32_t last_fg_ops;
    uint64_t last_fg_ms;
    uint32_t have_run;
    uint64_t last_run_ms;
} stfs_csg_stats_t;

/* 每次 tick 的环境读数（调用方填；本模块不读全局状态）。 */
typedef struct {
    uint32_t foreground_ops;   /* 前台 I/O 单调计数（每次前台 I/O 后 ++）；不变 = 空闲 */
    uint32_t queue_pages;      /* 当前待压页数；0 = 没活 */
    uint64_t now_ms;           /* 单调毫秒 */
} stfs_csg_env_t;

/* tick 判定结果。 */
typedef struct {
    uint32_t pages;            /* RUN 时 = 本次授权页数（1..budget）；其它 = 0 */
} stfs_csg_decision_t;

/* 缺省配置：enabled = 0（默认关），其余按 P1 形状取保守值。 */
void stfs_csg_defaults(stfs_csg_config_t *cfg);

/* 清零状态（不调也全 0 可接受，但显式调一次更稳）。 */
void stfs_csg_init(stfs_csg_stats_t *st);

/* 一次 tick：判本次放不放行、放几页；返回判定码（STFS_CSG_*），out->pages 同步填。 */
uint32_t stfs_csg_tick(stfs_csg_stats_t *st, const stfs_csg_config_t *cfg,
                       const stfs_csg_env_t *env, stfs_csg_decision_t *out);

/* 判定码名字（读数/日志用）。 */
const char *stfs_csg_reason_name(uint32_t code);

#endif /* STFS_CHUNK_SCHED_H */
