/*
 * test_wbsite.c — 写字节分桶的**对账自检**（票 #3 的判据，独立 TU / 独立二进制）
 * ============================================================================
 * 为什么单独一个二进制、而不是并进 test_main.c：
 *   本自检要在**同一份源码**上回答两个互相矛盾的命题：
 *     ① 开关打开（`-DSTFS_DBG_WB_SITES`）时 `sum([WBSITE] bytes) == io_write_bytes`；
 *     ② 开关关闭（默认构建）时 `io_write_bytes` 与改前逐字一致（只记一次基写）。
 *   ②只能在**没有该宏**的编译单元里判，故用同一份源码编两次（`verify_wbsite.py`），
 *   每次只断言自己那一侧 —— 两边都绿才算账闭合。
 *
 * 判据（三个用例，全部用**故意注入的写失败**触发包 20 的真实路径）：
 *   A. 首写失败、快速重试成功 ⇒ 设备收到 2 次基写 + 1 次事件区写。
 *   B. 首写与重试都失败   ⇒ 设备收到 2 次基写、**没有**事件区写。
 *      （这条正是"不能在包装层事后推算"的证据：`out_quick_retry` 在终局分支留 0。）
 *   C. 一次成功写（对照）  ⇒ 设备收到 1 次基写。
 * 设备侧的事实（次数/扇区）由测试设备自己数，不取 30 的自述。
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "test_device.h"
#include "storage.h"

#include <stdio.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (cond) {                                                            \
            g_pass++;                                                          \
        } else {                                                               \
            g_fail++;                                                          \
            printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                      \
    } while (0)

#define SECTOR_BYTES 512ull
#define WB_COUNT 8u   /* 一次写多少扇区（= 4 KiB 簇的扇区数） */

static uint8_t g_scratch[65536];
static uint8_t g_buf[65536];

static unsigned long long wb_bytes_at(uint32_t site)
{
    return (site < STFS_ST_WB_SITE_COUNT) ? g_stfs_st_wb_site_bytes[site] : 0ull;
}

static unsigned long long wb_bytes_sum(void)
{
    unsigned long long s = 0ull;
    uint32_t i;

    for (i = 0u; i < STFS_ST_WB_SITE_COUNT; i++) {
        s += g_stfs_st_wb_site_bytes[i];
    }
    return s;
}

static unsigned long long wb_calls_sum(void)
{
    unsigned long long s = 0ull;
    uint32_t i;

    for (i = 0u; i < STFS_ST_WB_SITE_COUNT; i++) {
        s += g_stfs_st_wb_site_calls[i];
    }
    return s;
}

extern unsigned long long g_stfs_st_quick_retry_done;
extern unsigned long long g_stfs_st_quick_retry_succeeded;

static int vol_open(test_device_t *td, stfs_st_context_t *ctx, stfs_handle_t *h)
{
    memset(ctx, 0, sizeof(*ctx));
    td_mk_safe_ctx(td, &ctx->safe);
    ctx->struct_size = (uint32_t)sizeof(*ctx);
    /* 位图不是本自检的对象：显式关掉，避免 open/flush 的派生写混进账里。 */
    ctx->flags = STFS_ST_OPEN_NO_BITMAP | STFS_ST_OPEN_NO_DISCARD;
    ctx->geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    ctx->geometry.cluster_size = 4096u;
    ctx->cluster_scratch = g_scratch;
    ctx->cluster_scratch_bytes = (uint32_t)sizeof(g_scratch);
    ctx->host.struct_size = (uint32_t)sizeof(stfs_st_host_fns_t);
    ctx->host.cookie = td;
    ctx->host.smart_read = td_smart_read;
    ctx->host.event_notify = td_notify;
    return stfs_st_open(ctx, h) == STFS_OK ? 1 : 0;
}

typedef struct case_obs {
    stfs_status_t rc;
    uint32_t quick;
    uint32_t gap;
    unsigned long long dev_writes;   /* 设备实际收到的写调用次数 */
    unsigned long long dev_sectors;  /* 设备实际写成功的扇区数 */
    unsigned long long io_delta;
    unsigned long long sum_delta;
    unsigned long long site_delta;
    unsigned long long retry_done_delta;   /* task-67 B：默认构建可见的重发/事件区计数 */
    unsigned long long retry_ok_delta;
} case_obs_t;

static void run_case(test_device_t *td, stfs_st_context_t *ctx, uint32_t fail_n,
                     uint32_t count, case_obs_t *obs)
{
    unsigned long long io0, sum0, site0;
    unsigned long long rd0, ro0;
    uint32_t w0;
    uint64_t s0;
    uint64_t lba;

    /* 每条用例都从"事件区干净"开始：否则上一条的槽会被复用，读盘次数不可比。 */
    td_zero(td, (uint64_t)STFS_LAYOUT_EVENT_LOG_LBA,
            (uint64_t)STFS_LAYOUT_EVENT_LOG_SECTORS);
    memset(g_buf, 0xA5, sizeof(g_buf));

    io0 = ctx->io_write_bytes;
    sum0 = wb_bytes_sum();
    site0 = wb_bytes_at(STFS_ST_WB_SITE_CLUSTER_HEADED);
    w0 = td->write_calls;
    s0 = td->sectors_written;
    rd0 = g_stfs_st_quick_retry_done;
    ro0 = g_stfs_st_quick_retry_succeeded;

    lba = ctx->geometry.segments[0].start_lba + 64u; /* 数据区里、不与元数据相邻 */
    td->fail_next_writes = fail_n;
    td->fail_next_reads = 0u;
    memset(obs, 0, sizeof(*obs));
    obs->rc = stfs_st_sector_write_site(ctx, lba, count, g_buf, &obs->gap,
                                        &obs->quick,
                                        STFS_ST_WB_SITE_CLUSTER_HEADED);
    obs->dev_writes = (unsigned long long)(td->write_calls - w0);
    obs->dev_sectors = (unsigned long long)(td->sectors_written - s0);
    obs->io_delta = (unsigned long long)(ctx->io_write_bytes - io0);
    obs->sum_delta = wb_bytes_sum() - sum0;
    obs->site_delta = wb_bytes_at(STFS_ST_WB_SITE_CLUSTER_HEADED) - site0;
    obs->retry_done_delta = g_stfs_st_quick_retry_done - rd0;
    obs->retry_ok_delta = g_stfs_st_quick_retry_succeeded - ro0;
}

static void show(const char *name, const case_obs_t *o)
{
    printf("  %-14s rc=%d quick=%u gap=%u  dev_writes=%llu dev_sectors=%llu "
           "io_write_bytes+=%llu  sum(sites)+=%llu  site=+%llu\n",
           name, (int)o->rc, o->quick, o->gap, o->dev_writes, o->dev_sectors,
           o->io_delta, o->sum_delta, o->site_delta);
}

int main(void)
{
    test_device_t td;
    stfs_st_context_t ctx;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    case_obs_t a, b, c;

#ifdef STFS_DBG_WB_SITES
    printf("mode = ON   (STFS_DBG_WB_SITES defined)\n");
#else
    printf("mode = OFF  (default build: 写路径零记账)\n");
#endif
    printf("count = %u sectors = %llu B per base write\n", WB_COUNT,
           (unsigned long long)WB_COUNT * SECTOR_BYTES);

    if (td_init(&td, TD_VOLUME_SECTORS) != STFS_OK) {
        printf("td_init 失败\n");
        return 2;
    }
    if (!vol_open(&td, &ctx, &h)) {
        printf("open 失败：自检无法进行\n");
        td_free(&td);
        return 2;
    }

    /* —— A：首写失败、快速重试成功（设备收到 2 次基写 + 1 次事件区写；事件区那扇区记在本站点） —— */
    run_case(&td, &ctx, 1u, WB_COUNT, &a);
    show("A 重试成功", &a);
    CHECK(a.rc == STFS_OK);
    CHECK(a.quick == 1u);
    CHECK(a.gap == 0u);
    CHECK(a.retry_done_delta == 1ull);       /* B：默认构建也看见重发（不靠 STFS_DBG_WB_SITES） */
    CHECK(a.retry_ok_delta == 1ull);         /* B：重试成功 ⇒ 事件区补写也可见 */
    CHECK(a.dev_writes == 3ull);              /* 基写 1 失败 + 基写 2 成功 + 事件 1 */
    CHECK(a.dev_sectors == (unsigned long long)WB_COUNT + 1ull);
#ifdef STFS_DBG_WB_SITES
    CHECK(a.io_delta == (unsigned long long)(2u * WB_COUNT + 1u) * SECTOR_BYTES);
    CHECK(a.sum_delta == a.io_delta);          /* ★ 判据：分桶之和 == io write bytes */
    CHECK(a.site_delta == (unsigned long long)(2u * WB_COUNT + 1u) * SECTOR_BYTES);
    CHECK(wb_calls_sum() >= a.dev_writes);
#else
    /* 默认构建：与改前逐字一致 —— 一次调用只记一次 count，分桶零自增。 */
    CHECK(a.io_delta == (unsigned long long)WB_COUNT * SECTOR_BYTES);
    CHECK(a.sum_delta == 0ull);
    CHECK(wb_bytes_sum() == 0ull);   /* 全局也必须是 0：默认构建不记任何桶 */
    CHECK(wb_calls_sum() == 0ull);
#endif

    /* —— B：首写与快速重试都失败（设备收到 2 次基写、无事件区写） —— */
    run_case(&td, &ctx, 2u, WB_COUNT, &b);
    show("B 重试也失败", &b);
    CHECK(b.rc != STFS_OK);                   /* 终局写错误，不许装成功 */
    CHECK(b.quick == 0u);                     /* 历史行为：终局分支留 0（正是不能事后推算的原因） */
    CHECK(b.retry_done_delta == 1ull);        /* B：重发发生（即使 quick 出参是 0） */
    CHECK(b.retry_ok_delta == 0ull);          /* B：重试失败 ⇒ 无事件区补写 */
    CHECK(b.dev_writes == 2ull);
    CHECK(b.dev_sectors == 0ull);             /* 两次都没写进去（测试设备失败即不落盘） */
#ifdef STFS_DBG_WB_SITES
    CHECK(b.io_delta == (unsigned long long)(2u * WB_COUNT) * SECTOR_BYTES);
    CHECK(b.sum_delta == b.io_delta);
    CHECK(b.site_delta == (unsigned long long)(2u * WB_COUNT) * SECTOR_BYTES);
#else
    CHECK(b.io_delta == (unsigned long long)WB_COUNT * SECTOR_BYTES);
    CHECK(b.sum_delta == 0ull);
#endif

    /* —— C：对照（无失败）—— */
    run_case(&td, &ctx, 0u, WB_COUNT, &c);
    show("C 一次成功", &c);
    CHECK(c.rc == STFS_OK);
    CHECK(c.quick == 0u);
    CHECK(c.retry_done_delta == 0ull);        /* B：干净写不增计数 */
    CHECK(c.retry_ok_delta == 0ull);
    CHECK(c.dev_writes == 1ull);
    CHECK(c.dev_sectors == (unsigned long long)WB_COUNT);
    CHECK(c.io_delta == (unsigned long long)WB_COUNT * SECTOR_BYTES);
#ifdef STFS_DBG_WB_SITES
    CHECK(c.sum_delta == c.io_delta);
#else
    CHECK(c.sum_delta == 0ull);
#endif

    (void)stfs_st_close(h);
    td_free(&td);

    printf("checks: pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail != 0) {
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("RESULT: OK\n");
    return 0;
}
