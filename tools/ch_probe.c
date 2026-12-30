/*
 * ch_probe.c — task-201 显式入口（诊断探针，不是产品路径）：空闲调度 + 移交协议
 * ============================================================================
 * 两个子命令：
 *   sched-bench  前台吞吐前后读数：关（默认）/ 开·空闲门 / 开·预算上限 / 开·SSD 门
 *                —— 前台线程读临时文件，worker 线程按调用方周期（100 ms，同 D39 worker 的
 *                调用形态）调 stfs_csg_tick()；放行时真跑 stfs_cw_compress（写侧）。
 *                调度器本身**不建线程**：这里的 worker 线程是「调用方既有 worker 周期」的模拟。
 *   approve FILE [--record FILE] 生成批准记录（封口）并打印 APPROVAL 行；--record 把记录落成 64 B 文件。
 *   verify-record FILE 读回 64 B 批准记录并校验（结构 + 字段 CRC；task-241）。
 *   handoff FILE 移交协议读数：批准记录、簇账（原文簇释放 / 新块占簇）、读回哈希、幂等重放、
 *                无批准拒写（0 次 store 调用）、预提交掉电回滚、提交点后掉电续完、重跑状态哈希一致。
 * 探针不复制协议逻辑：调度/移交全部走 chunk_sched.c / chunk_handoff.c（同一实现）。
 * 内存簇存储用 C0/test/handoff_harness.h（与测试同一脚手架）。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_sched_internal.h"
#include "chunk_handoff_internal.h"
#include "handoff_harness.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double qpc_ms(LONGLONG freq)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq;
}

/* ══════════════════════════ sched-bench ═════════════════════════════════ */

typedef struct {
    volatile LONG stop;
    volatile LONG fg_ops;
    int feed_fg;
    stfs_csg_config_t cfg;
    stfs_csg_stats_t stats;
    uint32_t queue_pages;
    uint32_t budget;
    uint8_t *cand;   uint32_t cand_size;
    uint8_t *data;   uint32_t data_cap;
    uint8_t *table;  uint32_t table_cap;
    uint8_t *scratch;
    uint8_t *page_buf;
    uint8_t *ws_raw; void *ws;
    uint32_t compress_calls;
    uint32_t compress_errors;
    double worker_ms;
    LONGLONG freq;
} bench_t;

static void bench_fill_text(uint8_t *p, uint32_t n)
{
    static const char pat[] =
        "stfs chunk sched bench payload 0123456789 abcdefghijklmnopqrstuvwxyz\n";
    uint32_t len = (uint32_t)(sizeof(pat) - 1u);
    uint32_t i;
    for (i = 0u; i < n; i++) { p[i] = (uint8_t)pat[i % len]; }
}

static DWORD WINAPI sched_worker(LPVOID arg)
{
    bench_t *b = (bench_t *)arg;

    while (InterlockedCompareExchange(&b->stop, 0, 0) == 0) {
        stfs_csg_env_t env;
        stfs_csg_decision_t d;
        uint32_t code;
        Sleep(b->cfg.tick_interval_ms > 0u ? b->cfg.tick_interval_ms : 10u);
        if (InterlockedCompareExchange(&b->stop, 0, 0) != 0) { break; }
        env.foreground_ops = (b->feed_fg != 0) ? (uint32_t)InterlockedCompareExchange(&b->fg_ops, 0, 0) : 0u;
        env.queue_pages = b->queue_pages;
        env.now_ms = (uint64_t)qpc_ms(b->freq);
        code = stfs_csg_tick(&b->stats, &b->cfg, &env, &d);
        if (code == STFS_CSG_RUN) {
            stfs_cw_options_t o;
            stfs_cw_io_t io;
            stfs_cw_result_t r;
            double t0 = qpc_ms(b->freq);
            int32_t rc;
            memset(&o, 0, sizeof(o));
            o.struct_size = (uint32_t)sizeof(o);
            o.chunk_pages = 4u;
            o.min_saving_permille = 250u;
            memset(&io, 0, sizeof(io));
            io.data_out = b->data; io.data_cap = b->data_cap;
            io.table_out = b->table; io.table_cap = b->table_cap;
            io.scratch = b->scratch; io.scratch_cap = STFS_CW_SCRATCH_BYTES;
            io.page_buf = b->page_buf; io.page_buf_cap = STFS_CW_PAGE_BYTES;
            io.lz4_workspace = b->ws; io.lz4_workspace_bytes = STFS_LZ4_WORKSPACE_BYTES;
            rc = stfs_cw_compress(b->cand, b->cand_size, &o, &io, &r);
            b->worker_ms += qpc_ms(b->freq) - t0;
            b->compress_calls++;
            if (rc != STFS_CW_OK) { b->compress_errors++; }
        }
    }
    return 0;
}

/* 前台负载：单核 CPU 密集循环（64 KiB 缓冲逐字混叠；不碰盘 ⇒ 不受本机 IO 负载漂移影响）。
 * 前后台被固定在同一颗核上跑（最坏情况：共用 1 核）——worker 占多少 CPU，前台就掉多少吞吐。 */
static double fg_cpu_loop(const uint8_t *buf, uint32_t chunk,
                          uint64_t target_bytes, volatile LONG *fg_ops,
                          volatile uint32_t *sink, LONGLONG freq)
{
    LARGE_INTEGER t0;
    LARGE_INTEGER t1;
    uint64_t done = 0ull;
    uint32_t acc = 0x1234567u;
    uint32_t words = chunk / 4u;
    const uint32_t *w = (const uint32_t *)buf;
    double sec;

    QueryPerformanceCounter(&t0);
    while (done < target_bytes) {
        uint32_t i;
        for (i = 0u; i < words; i++) { acc = ((acc << 5) ^ (acc >> 3)) + w[i]; }
        done += (uint64_t)chunk;
        if (fg_ops != NULL) { (void)InterlockedIncrement(fg_ops); }
    }
    QueryPerformanceCounter(&t1);
    if (sink != NULL) { *sink = acc; }
    sec = (double)(t1.QuadPart - t0.QuadPart) / (double)freq;
    if (sec <= 0.0) { return 0.0; }
    return (double)done / sec / (1024.0 * 1024.0);
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x < y) ? -1 : ((x > y) ? 1 : 0);
}

static double median_of(double *v, int n)
{
    qsort(v, (size_t)n, sizeof(double), cmp_double);
    return v[n / 2];
}

static double ft_ms_span(const FILETIME *k0, const FILETIME *u0,
                         const FILETIME *k1, const FILETIME *u1)
{
    ULARGE_INTEGER a;
    ULARGE_INTEGER b;
    ULARGE_INTEGER c;
    ULARGE_INTEGER d;
    a.LowPart = k0->dwLowDateTime; a.HighPart = k0->dwHighDateTime;
    b.LowPart = u0->dwLowDateTime; b.HighPart = u0->dwHighDateTime;
    c.LowPart = k1->dwLowDateTime; c.HighPart = k1->dwHighDateTime;
    d.LowPart = u1->dwLowDateTime; d.HighPart = u1->dwHighDateTime;
    return ((double)(c.QuadPart + d.QuadPart) - (double)(a.QuadPart + b.QuadPart)) / 10000.0;
}

typedef struct {
    const char *name;
    uint32_t enabled;
    uint32_t rotational;
    uint32_t idle_window_ms;
    int feed_fg;
} arm_t;

static int cmd_sched_bench(int argc, char **argv)
{
    int rounds = 5;
    uint32_t budget_pages = STFS_CSG_DEFAULT_BUDGET_PAGES;
    uint32_t interval_ms = STFS_CSG_DEFAULT_TICK_INTERVAL_MS;
    uint32_t idle_window_ms = STFS_CSG_DEFAULT_IDLE_WINDOW_MS;
    uint32_t chunk_bytes = 65536u;
    uint64_t fg_target = 2048ull * 1024ull * 1024ull;
    int i;
    LARGE_INTEGER fr;
    LONGLONG freq;
    bench_t b;
    arm_t arms[4];
    double med[4];
    double med_cpu[4];
    int narrms = 4;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--rounds") == 0 && i + 1 < argc) { rounds = atoi(argv[++i]); }
        else if (strcmp(argv[i], "--budget-pages") == 0 && i + 1 < argc) { budget_pages = (uint32_t)strtoul(argv[++i], NULL, 10); }
        else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) { interval_ms = (uint32_t)strtoul(argv[++i], NULL, 10); }
        else if (strcmp(argv[i], "--idle-window-ms") == 0 && i + 1 < argc) { idle_window_ms = (uint32_t)strtoul(argv[++i], NULL, 10); }
        else { printf("usage: ch_probe sched-bench [--rounds N] [--budget-pages N] [--interval-ms N] [--idle-window-ms N]\n"); return 2; }
    }
    if (rounds < 1) { rounds = 1; }
    QueryPerformanceFrequency(&fr);
    freq = fr.QuadPart;

    memset(&b, 0, sizeof(b));
    b.freq = freq;
    b.budget = budget_pages;
    b.cand_size = budget_pages * 4096u;
    b.cand = (uint8_t *)calloc(1u, b.cand_size);
    b.data_cap = stfs_cw_data_bytes_max(b.cand_size);
    b.data = (uint8_t *)calloc(1u, b.data_cap);
    b.table_cap = stfs_cw_table_bytes_needed(b.cand_size, 4u);
    b.table = (uint8_t *)calloc(1u, b.table_cap);
    b.scratch = (uint8_t *)calloc(1u, STFS_CW_SCRATCH_BYTES);
    b.page_buf = (uint8_t *)calloc(1u, STFS_CW_PAGE_BYTES);
    b.ws_raw = (uint8_t *)calloc(1u, STFS_LZ4_WORKSPACE_BYTES + 8u);
    if (b.cand == NULL || b.data == NULL || b.table == NULL || b.scratch == NULL ||
        b.page_buf == NULL || b.ws_raw == NULL) {
        printf("ERROR out of memory\n");
        return 1;
    }
    b.ws = (void *)(((uintptr_t)b.ws_raw + 3u) & ~(uintptr_t)3u);
    bench_fill_text(b.cand, b.cand_size);
    b.queue_pages = budget_pages;

    arms[0].name = "off";        arms[0].enabled = 0u; arms[0].rotational = 1u; arms[0].idle_window_ms = idle_window_ms; arms[0].feed_fg = 1;
    arms[1].name = "on-idle";    arms[1].enabled = 1u; arms[1].rotational = 1u; arms[1].idle_window_ms = idle_window_ms; arms[1].feed_fg = 1;
    arms[2].name = "on-budget";  arms[2].enabled = 1u; arms[2].rotational = 1u; arms[2].idle_window_ms = 0u; arms[2].feed_fg = 0;
    arms[3].name = "on-ssd";     arms[3].enabled = 1u; arms[3].rotational = 0u; arms[3].idle_window_ms = 0u; arms[3].feed_fg = 0;

    printf("SCHED-BENCH fg=cpu-loop fg_target=%lluMiB chunk=%uB rounds=%d budget=%upages interval=%ums idle=%ums pin=core0 priority=HIGH (fg_cpu_ms has 15.6ms tick granularity: informational only)\n",
           (unsigned long long)(fg_target >> 20), (unsigned)chunk_bytes,
           rounds, (unsigned)budget_pages, (unsigned)interval_ms, (unsigned)idle_window_ms);

    /* 固定在同一颗核上量（最坏情况：前台与 worker 共用 1 核）；各臂按轮交替，
     * 用同轮 off 做基线算配对降幅 ⇒ 抵消机器负载漂移。 */
    if (SetProcessAffinityMask(GetCurrentProcess(), (DWORD_PTR)1) == 0) {
        printf("WARN affinity pin failed\n");
    }
    if (SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS) == 0) {
        printf("WARN priority class failed\n");
    }
    {
        double mbps_m[4][16];
        double drop_m[4][16];
        double cpu_mbps_m[4][16];
        double cpu_drop_m[4][16];
        double tot_wall[4] = {0.0, 0.0, 0.0, 0.0};
        double tot_cpu[4] = {0.0, 0.0, 0.0, 0.0};
        uint32_t tot_calls[4] = {0u, 0u, 0u, 0u};
        uint32_t tot_perm[4] = {0u, 0u, 0u, 0u};
        uint32_t tot_pages[4] = {0u, 0u, 0u, 0u};
        uint32_t tot_ticks[4] = {0u, 0u, 0u, 0u};
        uint32_t tot_skip[4][STFS_CSG_SKIP_COUNT];
        double tot_ms[4] = {0.0, 0.0, 0.0, 0.0};
        uint8_t *buf = (uint8_t *)malloc(chunk_bytes);
        int r;
        int a2;
        if (buf == NULL) { return 1; }
        for (i = 0; i < (int)chunk_bytes; i++) { buf[i] = (uint8_t)((i * 131) ^ (i >> 7)); }
        if (rounds > 16) { rounds = 16; }
        memset(tot_skip, 0, sizeof(tot_skip));
        memset(mbps_m, 0, sizeof(mbps_m));
        memset(drop_m, 0, sizeof(drop_m));
        memset(cpu_mbps_m, 0, sizeof(cpu_mbps_m));
        memset(cpu_drop_m, 0, sizeof(cpu_drop_m));
        for (r = 0; r < rounds; r++) {
            double off_mbps = 0.0;
            double off_cpu_mbps = 0.0;
            for (a2 = 0; a2 < narrms; a2++) {
                HANDLE th;
                volatile uint32_t sink = 0u;
                double val;
                double cpu_mbps;
                double cpu_ms;
                double wall_ms;
                uint32_t z;
                FILETIME tk0, tu0, tk1, tu1, tc, te;
                LARGE_INTEGER w0, w1;
                stfs_csg_defaults(&b.cfg);
                b.cfg.enabled = arms[a2].enabled;
                b.cfg.media_rotational = arms[a2].rotational;
                b.cfg.idle_window_ms = arms[a2].idle_window_ms;
                b.cfg.tick_interval_ms = interval_ms;
                b.cfg.budget_pages_per_tick = budget_pages;
                b.cfg.max_pages_total = 0u;
                stfs_csg_init(&b.stats);
                b.feed_fg = arms[a2].feed_fg;
                InterlockedExchange(&b.fg_ops, 0);
                b.compress_calls = 0u;
                b.compress_errors = 0u;
                b.worker_ms = 0.0;
                InterlockedExchange(&b.stop, 0);
                th = CreateThread(NULL, 0, sched_worker, &b, 0, NULL);
                GetThreadTimes(GetCurrentThread(), &tc, &te, &tk0, &tu0);
                QueryPerformanceCounter(&w0);
                val = fg_cpu_loop(buf, chunk_bytes, fg_target,
                                  arms[a2].feed_fg != 0 ? &b.fg_ops : NULL, &sink, freq);
                QueryPerformanceCounter(&w1);
                GetThreadTimes(GetCurrentThread(), &tc, &te, &tk1, &tu1);
                wall_ms = (double)(w1.QuadPart - w0.QuadPart) * 1000.0 / (double)freq;
                cpu_ms = ft_ms_span(&tk0, &tu0, &tk1, &tu1);
                cpu_mbps = (cpu_ms > 0.0) ? ((double)(fg_target >> 20) / (cpu_ms / 1000.0)) : 0.0;
                InterlockedExchange(&b.stop, 1);
                if (th != NULL) { WaitForSingleObject(th, 5000); CloseHandle(th); }
                mbps_m[a2][r] = val;
                cpu_mbps_m[a2][r] = cpu_mbps;
                if (a2 == 0) { off_mbps = val; off_cpu_mbps = cpu_mbps; }
                drop_m[a2][r] = (a2 > 0 && off_mbps > 0.0)
                                    ? (off_mbps - val) / off_mbps * 100.0 : 0.0;
                cpu_drop_m[a2][r] = (a2 > 0 && off_cpu_mbps > 0.0)
                                        ? (off_cpu_mbps - cpu_mbps) / off_cpu_mbps * 100.0 : 0.0;
                tot_calls[a2] += b.compress_calls;
                tot_perm[a2] += b.stats.permitted_ticks;
                tot_pages[a2] += b.stats.pages_granted;
                tot_ticks[a2] += b.stats.ticks;
                tot_ms[a2] += b.worker_ms;
                tot_wall[a2] += wall_ms;
                tot_cpu[a2] += cpu_ms;
                for (z = 0u; z < STFS_CSG_SKIP_COUNT; z++) { tot_skip[a2][z] += b.stats.skipped[z]; }
                printf("  round=%d arm=%-9s MBps=%.1f cpu_MBps=%.1f fg_cpu_ms=%.1f wall_ms=%.1f worker_ms=%.2f comp_calls=%u\n",
                       r + 1, arms[a2].name, val, cpu_mbps, cpu_ms, wall_ms, b.worker_ms,
                       (unsigned)b.compress_calls);
            }
        }
        free(buf);
        for (a2 = 0; a2 < narrms; a2++) {
            double duty = (tot_wall[a2] > 0.0) ? tot_ms[a2] / tot_wall[a2] * 100.0 : 0.0;
            med[a2] = median_of(mbps_m[a2], rounds);
            med_cpu[a2] = median_of(cpu_mbps_m[a2], rounds);
            printf("SCHED arm=%-9s median_MBps=%.1f median_cpu_MBps=%.1f worker_duty_pct=%.3f total_ticks=%u permitted=%u pages=%u comp_calls=%u comp_ms=%.2f skipped{disabled=%u,nonrot=%u,nowork=%u,busy=%u,budget=%u,interval=%u}\n",
                   arms[a2].name, med[a2], med_cpu[a2], duty, (unsigned)tot_ticks[a2],
                   (unsigned)tot_perm[a2], (unsigned)tot_pages[a2], (unsigned)tot_calls[a2],
                   tot_ms[a2],
                   (unsigned)tot_skip[a2][STFS_CSG_SKIP_DISABLED],
                   (unsigned)tot_skip[a2][STFS_CSG_SKIP_NOT_ROTATIONAL],
                   (unsigned)tot_skip[a2][STFS_CSG_SKIP_NO_WORK],
                   (unsigned)tot_skip[a2][STFS_CSG_SKIP_BUSY],
                   (unsigned)tot_skip[a2][STFS_CSG_SKIP_BUDGET],
                   (unsigned)tot_skip[a2][STFS_CSG_SKIP_INTERVAL]);
        }
        for (a2 = 1; a2 < narrms - 1; a2++) {
            double dmed;
            double cmed;
            double duty = (tot_wall[a2] > 0.0) ? tot_ms[a2] / tot_wall[a2] * 100.0 : 0.0;
            dmed = median_of(drop_m[a2], rounds);
            cmed = median_of(cpu_drop_m[a2], rounds);
            printf("DROP arm=%-9s baseline_median=%.1f MBps_median=%.1f median_paired_wall_drop=%.2f%% worker_duty_pct=%.3f duty_bound_5pct=%s wall_within_5pct=%s\n",
                   arms[a2].name, med[0], med[a2], dmed, duty,
                   (duty <= 5.0) ? "YES" : "NO", (dmed <= 5.0) ? "YES" : "NO");
            (void)cmed;
        }
        printf("GATE arm=%-9s skipped_nonrot=%u permitted=%u pages_granted=%u comp_calls=%u (SSD gate: no work regardless of load)\n",
               arms[3].name, (unsigned)tot_skip[3][STFS_CSG_SKIP_NOT_ROTATIONAL],
               (unsigned)tot_perm[3], (unsigned)tot_pages[3], (unsigned)tot_calls[3]);
    }

    free(b.cand); free(b.data); free(b.table); free(b.scratch);
    free(b.page_buf); free(b.ws_raw);
    return 0;
}

/* ══════════════════════════ handoff ═════════════════════════════════════ */

static uint8_t *probe_read_file(const char *path, uint32_t *out_len)
{
    FILE *f = fopen(path, "rb");
    long sz;
    uint8_t *buf;
    if (f == NULL) { return NULL; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz <= 0 || (unsigned long)sz > 16ul * 1024ul * 1024ul) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    buf = (uint8_t *)malloc((size_t)sz);
    if (buf == NULL) { fclose(f); return NULL; }
    if (fread(buf, 1u, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (uint32_t)sz;
    return buf;
}

typedef struct {
    hv_t hv;
    stfs_ch_store_t st;
    stfs_ch_job_t job;
    stfs_ch_approval_t appr;
    stfs_ch_io_t io;
    stfs_ch_result_t res;
    uint8_t *src;
    uint8_t *data;
    uint8_t *table;
    uint8_t *scratch;
    uint8_t *page_buf;
    uint8_t *readback;
    uint8_t *checkbuf;
    uint8_t *ws_raw;
    uint32_t size;
    uint32_t src_crc;
    uint32_t src_fnv;
} pf_t;

static uint32_t pf_fnv1a(const uint8_t *p, uint32_t n)
{
    uint32_t fnv = 2166136261u;
    uint32_t i;
    for (i = 0u; i < n; i++) { fnv ^= (uint32_t)p[i]; fnv *= 16777619u; }
    return fnv;
}

static int pf_file_matches(const pf_t *t)
{
    if (hv_read_file((hv_t *)&t->hv, t->checkbuf, t->size) != 0) { return 0; }
    return (memcmp(t->checkbuf, t->src, t->size) == 0) ? 1 : 0;
}

static uint32_t pf_journal_phase(const pf_t *t)
{
    if (t->hv.journal_len < 12u) { return 0u; }
    return (uint32_t)t->hv.journal[8] | ((uint32_t)t->hv.journal[9] << 8) |
           ((uint32_t)t->hv.journal[10] << 16) | ((uint32_t)t->hv.journal[11] << 24);
}

static void pf_reset(pf_t *t)
{
    hv_load(&t->hv, t->src, t->size, 4u);
    hv_store(&t->hv, &t->st);
    memset(&t->res, 0, sizeof(t->res));
}

static int cmd_handoff(const char *path)
{
    pf_t t;
    uint32_t len = 0u;
    uint8_t *file;
    uint32_t orig;
    uint32_t data_cap;
    uint32_t table_cap;
    uint32_t dc;
    uint32_t tc;
    uint32_t nclusters;
    uint32_t clean_hash;
    uint32_t clean_used;
    uint32_t clean_ops;
    uint32_t state_refused0;
    int32_t rc;
    void *ws;
    ULONGLONG wall_ms;

    file = probe_read_file(path, &len);
    if (file == NULL) { printf("ERROR cannot read %s (size 1..16MiB)\n", path); return 1; }
    memset(&t, 0, sizeof(t));
    t.size = len;
    t.src_crc = hv_crc32c(file, len);
    t.src_fnv = pf_fnv1a(file, len);
    orig = (uint32_t)(((uint64_t)len + HV_PAYLOAD - 1u) / HV_PAYLOAD);
    data_cap = stfs_cw_data_bytes_max(len);
    table_cap = stfs_cw_table_bytes_needed(len, 4u);
    dc = (uint32_t)(((uint64_t)data_cap + HV_PAYLOAD - 1u) / HV_PAYLOAD);
    tc = (uint32_t)(((uint64_t)table_cap + HV_PAYLOAD - 1u) / HV_PAYLOAD);
    nclusters = orig + dc + tc + 16u;
    t.src = file;
    t.data = (uint8_t *)calloc(1u, data_cap);
    t.table = (uint8_t *)calloc(1u, table_cap);
    t.scratch = (uint8_t *)calloc(1u, STFS_CW_SCRATCH_BYTES);
    t.page_buf = (uint8_t *)calloc(1u, STFS_CW_PAGE_BYTES);
    t.readback = (uint8_t *)calloc(1u, len);
    t.checkbuf = (uint8_t *)calloc(1u, len);
    t.ws_raw = (uint8_t *)calloc(1u, STFS_LZ4_WORKSPACE_BYTES + 8u);
    if (t.data == NULL || t.table == NULL || t.scratch == NULL || t.page_buf == NULL ||
        t.readback == NULL || t.checkbuf == NULL || t.ws_raw == NULL ||
        hv_init(&t.hv, nclusters) != 0) {
        printf("ERROR out of memory\n");
        return 1;
    }
    ws = (void *)(((uintptr_t)t.ws_raw + 3u) & ~(uintptr_t)3u);
    memset(&t.io, 0, sizeof(t.io));
    t.io.src = t.src;            t.io.src_cap = len;
    t.io.data = t.data;          t.io.data_cap = data_cap;
    t.io.table = t.table;        t.io.table_cap = table_cap;
    t.io.scratch = t.scratch;    t.io.scratch_cap = STFS_CW_SCRATCH_BYTES;
    t.io.page_buf = t.page_buf;  t.io.page_buf_cap = STFS_CW_PAGE_BYTES;
    t.io.lz4_workspace = ws;     t.io.lz4_workspace_bytes = STFS_LZ4_WORKSPACE_BYTES;
    t.io.readback = t.readback;  t.io.readback_cap = len;
    {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        wall_ms = (((ULONGLONG)ft.dwHighDateTime << 32) | (ULONGLONG)ft.dwLowDateTime) / 10000ull;
    }
    memset(&t.job, 0, sizeof(t.job));
    t.job.job_id = 0x2010000000000001ull;
    t.job.file_size = len;
    t.job.chunk_pages = 4u;
    t.job.min_saving_permille = 250u;
    t.job.orig_first_cluster = 0ull;
    t.job.orig_clusters = orig;
    memset(&t.appr, 0, sizeof(t.appr));
    t.appr.job_id = t.job.job_id;
    t.appr.src_size = len;
    t.appr.src_crc32c = t.src_crc;
    t.appr.src_fnv1a = t.src_fnv;
    t.appr.approver_id = 0x201u;
    t.appr.approved_at_ms = (uint64_t)wall_ms;
    t.appr.approved = 1u;
    stfs_ch_approval_seal(&t.appr);

    printf("HANDOFF-PROBE file=%s size=%u orig_clusters=%u src_crc32c=%08x src_fnv1a=%08x\n",
           path, (unsigned)len, (unsigned)orig, (unsigned)t.src_crc, (unsigned)t.src_fnv);
    printf("APPROVAL job=%016llx approver=%u approved_at_ms=%llu approved=1 record_crc32c=%08x\n",
           (unsigned long long)t.appr.job_id, (unsigned)t.appr.approver_id,
           (unsigned long long)t.appr.approved_at_ms, (unsigned)t.appr.record_crc32c);

    /* ① 正常移交 */
    pf_reset(&t);
    rc = stfs_ch_run(&t.st, &t.job, &t.appr, &t.io, &t.res);
    printf("HANDOFF rc=%d(%s) phase=%u saved_permille=%u verify_pages=%u approval_ok=%u readback_ok=%u\n",
           (int)rc, (rc == STFS_CH_OK) ? "OK" : (rc == STFS_CH_SKIPPED ? "SKIPPED" : "ERR"),
           (unsigned)t.res.phase, (unsigned)t.res.saved_permille, (unsigned)t.res.verify_pages,
           (unsigned)t.res.approval_ok, (unsigned)t.res.readback_ok);
    printf("HANDOFF clusters before=%u after=%u new_data=%u new_table=%u freed_source=%u freed_staged=%u\n",
           (unsigned)orig, (unsigned)t.hv.used_count, (unsigned)t.res.data_clusters,
           (unsigned)t.res.table_clusters, (unsigned)t.res.freed_source_clusters,
           (unsigned)t.res.freed_staged_clusters);
    printf("HANDOFF source_range_used_after=%u map_version=%u journal_phase=%u content_match=%d\n",
           (unsigned)hv_used_in_range(&t.hv, t.hv.orig_first, t.hv.orig_clusters),
           (unsigned)t.hv.map_version, (unsigned)pf_journal_phase(&t), pf_file_matches(&t));
    printf("HASH readback_crc32c=%08x source_crc32c=%08x readback_fnv1a=%08x source_fnv1a=%08x equal=%d\n",
           (unsigned)t.res.readback_crc32c, (unsigned)t.src_crc,
           (unsigned)t.res.readback_fnv1a, (unsigned)t.src_fnv,
           (t.res.readback_crc32c == t.src_crc && t.res.readback_fnv1a == t.src_fnv) ? 1 : 0);
    clean_hash = hv_state_hash(&t.hv);
    clean_used = t.hv.used_count;
    clean_ops = t.hv.ops;

    /* ② 幂等重放 */
    {
        uint32_t jw = t.hv.journal_writes;
        memset(&t.res, 0, sizeof(t.res));
        rc = stfs_ch_run(&t.st, &t.job, &t.appr, &t.io, &t.res);
        printf("REPLAY rc=%d idempotent=%u journal_writes_delta=%u used_clusters_same=%d readback_ok=%u\n",
               (int)rc, (unsigned)t.res.idempotent,
               (unsigned)(t.hv.journal_writes - jw),
               (t.hv.used_count == clean_used) ? 1 : 0, (unsigned)t.res.readback_ok);
    }

    /* ③ 无批准 ⇒ 拒、0 次 store 调用 */
    pf_reset(&t);
    state_refused0 = hv_state_hash(&t.hv);
    {
        stfs_ch_approval_t no = t.appr;
        no.approved = 0u;
        stfs_ch_approval_seal(&no);
        memset(&t.res, 0, sizeof(t.res));
        rc = stfs_ch_run(&t.st, &t.job, &no, &t.io, &t.res);
        printf("REFUSED rc=%d(%s) store_ops=%u state_unchanged=%d map_version=%u used=%u\n",
               (int)rc, (rc == STFS_CH_ERR_NOT_APPROVED) ? "NOT_APPROVED" : "OTHER",
               (unsigned)t.hv.ops, (hv_state_hash(&t.hv) == state_refused0) ? 1 : 0,
               (unsigned)t.hv.map_version, (unsigned)t.hv.used_count);
    }

    /* ④ 预提交掉电（第 9 个 store 回调：verify 前读回 table）⇒ 回滚 ⇒ 重跑一致 */
    pf_reset(&t);
    t.hv.crash_at = 9u;
    rc = stfs_ch_run(&t.st, &t.job, &t.appr, &t.io, &t.res);
    printf("CRASH-PRE rc=%d(%s) used=%u map_version=%u journal_phase=%u\n",
           (int)rc, (rc == STFS_CH_ERR_INTERRUPTED) ? "INTERRUPTED" : "OTHER",
           (unsigned)t.hv.used_count, (unsigned)t.hv.map_version, (unsigned)pf_journal_phase(&t));
    t.hv.crash_at = 0u;
    rc = stfs_ch_recover(&t.st, &t.job, &t.res);
    printf("ROLLBACK rc=%d recovered=%u rolled_back=%u freed_staged=%u phase=%u used=%u map_version=%u journal_phase=%u content_match=%d\n",
           (int)rc, (unsigned)t.res.recovered, (unsigned)t.res.rolled_back,
           (unsigned)t.res.freed_staged_clusters, (unsigned)t.res.phase,
           (unsigned)t.hv.used_count, (unsigned)t.hv.map_version,
           (unsigned)pf_journal_phase(&t), pf_file_matches(&t));
    memset(&t.res, 0, sizeof(t.res));
    rc = stfs_ch_run(&t.st, &t.job, &t.appr, &t.io, &t.res);
    printf("RERUN-AFTER-ROLLBACK rc=%d readback_ok=%u state_hash=%08x clean_hash=%08x consistent=%d used=%u map_version=%u\n",
           (int)rc, (unsigned)t.res.readback_ok, (unsigned)hv_state_hash(&t.hv),
           (unsigned)clean_hash, (hv_state_hash(&t.hv) == clean_hash) ? 1 : 0,
           (unsigned)t.hv.used_count, (unsigned)t.hv.map_version);

    /* ⑤ 提交点之后掉电（第 12 个 store 回调 = journal COMMITTED 写前；commit_map 已落）⇒ 续完 */
    pf_reset(&t);
    t.hv.crash_at = 12u;
    rc = stfs_ch_run(&t.st, &t.job, &t.appr, &t.io, &t.res);
    printf("CRASH-POST rc=%d(%s) used=%u map_version=%u journal_phase=%u\n",
           (int)rc, (rc == STFS_CH_ERR_INTERRUPTED) ? "INTERRUPTED" : "OTHER",
           (unsigned)t.hv.used_count, (unsigned)t.hv.map_version, (unsigned)pf_journal_phase(&t));
    t.hv.crash_at = 0u;
    rc = stfs_ch_recover(&t.st, &t.job, &t.res);
    printf("RECOVER-POST rc=%d recovered=%u freed_source=%u phase=%u used=%u map_version=%u journal_phase=%u content_match=%d state_hash=%08x clean_hash=%08x consistent=%d\n",
           (int)rc, (unsigned)t.res.recovered, (unsigned)t.res.freed_source_clusters,
           (unsigned)t.res.phase, (unsigned)t.hv.used_count, (unsigned)t.hv.map_version,
           (unsigned)pf_journal_phase(&t), pf_file_matches(&t),
           (unsigned)hv_state_hash(&t.hv), (unsigned)clean_hash,
           (hv_state_hash(&t.hv) == clean_hash) ? 1 : 0);
    memset(&t.res, 0, sizeof(t.res));
    rc = stfs_ch_run(&t.st, &t.job, &t.appr, &t.io, &t.res);
    printf("REPLAY-AFTER-RECOVER rc=%d idempotent=%u readback_ok=%u\n",
           (int)rc, (unsigned)t.res.idempotent, (unsigned)t.res.readback_ok);

    printf("PROBE-CLEAN clean_ops=%u clean_used=%u\n", (unsigned)clean_ops, (unsigned)clean_used);
    free(file); free(t.data); free(t.table); free(t.scratch); free(t.page_buf);
    free(t.readback); free(t.checkbuf); free(t.ws_raw); hv_destroy(&t.hv);
    return 0;
}


/* ── approve FILE：**批准 UI 的命令行面**（task-227）────────────────────────────
 * 读文件 → 算出与 chunk_write 同口径的源指纹（CRC32C / FNV-1a）→ 造一枚封口批准记录
 * （stfs_ch_approval_seal 的 CRC 口径）→ 打印成一行机器可读的 APPROVAL 记录。
 * 调用方拿这行里的 job / approver / approved_at_ms / record_crc32c 填进 40 的
 * stfs_meta_file_compress_req_t（stfs_meta_file_compress_handoff 的闸门会再验一遍）。
 * 默认：job = fnv<<32 | crc（同一份原文同一作业号 ⇒ 批准绑定这份内容）；approver=1；
 * approved_at_ms = 当前墙上时钟（ms）。可选覆盖：--job <n> --approver <n> --at <ms>。
 */
static uint32_t chp_crc32c(uint32_t crc, const uint8_t *p, size_t n)
{
    size_t i;
    uint32_t b;

    for (i = 0u; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (b = 0u; b < 8u; b++) { crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u))); }
    }
    return crc;
}

static uint32_t chp_fnv1a(const uint8_t *p, size_t n)
{
    size_t i;
    uint32_t h = 2166136261u;

    for (i = 0u; i < n; i++) { h ^= (uint32_t)p[i]; h *= 16777619u; }
    return h;
}

static int cmd_approve(int argc, char **argv)
{
    const char *path = NULL;
    const char *rec_path = NULL;
    uint64_t job = 0ull;
    uint32_t approver = 1u;
    uint64_t at_ms = 0ull;
    FILE *fp;
    long sz;
    uint8_t *buf;
    size_t got;
    uint32_t crc;
    uint32_t fnv;
    stfs_ch_approval_t a;
    int i;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--job") == 0 && i + 1 < argc) { job = strtoull(argv[++i], NULL, 0); }
        else if (strcmp(argv[i], "--approver") == 0 && i + 1 < argc) { approver = (uint32_t)strtoul(argv[++i], NULL, 0); }
        else if (strcmp(argv[i], "--at") == 0 && i + 1 < argc) { at_ms = strtoull(argv[++i], NULL, 0); }
        else if (strcmp(argv[i], "--record") == 0 && i + 1 < argc) { rec_path = argv[++i]; }
        else if (path == NULL) { path = argv[i]; }
        else { printf("usage: ch_probe approve FILE [--job N] [--approver N] [--at MS] [--record FILE]\n"); return 2; }
    }
    if (path == NULL) { printf("usage: ch_probe approve FILE [--job N] [--approver N] [--at MS] [--record FILE]\n"); return 2; }
    fp = fopen(path, "rb");
    if (fp == NULL) { printf("APPROVE-ERR open-failed file=%s\n", path); return 2; }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); printf("APPROVE-ERR seek\n"); return 2; }
    sz = ftell(fp);
    if (sz <= 0 || (unsigned long)sz > 0x7FFFFFFFul) { fclose(fp); printf("APPROVE-ERR size\n"); return 2; }
    rewind(fp);
    buf = (uint8_t *)malloc((size_t)sz);
    if (buf == NULL) { fclose(fp); printf("APPROVE-ERR alloc\n"); return 2; }
    got = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) { free(buf); printf("APPROVE-ERR read\n"); return 2; }
    crc = chp_crc32c(0xFFFFFFFFu, buf, got) ^ 0xFFFFFFFFu;
    fnv = chp_fnv1a(buf, got);
    free(buf);
    if (job == 0ull) { job = ((uint64_t)fnv << 32) | (uint64_t)crc; }
    if (at_ms == 0ull) { at_ms = (uint64_t)time(NULL) * 1000ull; }
    memset(&a, 0, sizeof(a));
    a.job_id = job;
    a.src_size = (uint32_t)sz;
    a.src_crc32c = crc;
    a.src_fnv1a = fnv;
    a.approver_id = approver;
    a.approved_at_ms = at_ms;
    a.approved = 1u;
    stfs_ch_approval_seal(&a);
    printf("APPROVAL file=%s size=%u src_crc32c=%08x src_fnv1a=%08x job=%016llx approver=%u ",
           path, (unsigned)a.src_size, (unsigned)crc, (unsigned)fnv,
           (unsigned long long)a.job_id, (unsigned)a.approver_id);
    printf("approved_at_ms=%llu approved=1 record_crc32c=%08x\n",
           (unsigned long long)a.approved_at_ms, (unsigned)a.record_crc32c);
    if (rec_path != NULL) {
        /* task-241：把这份批准记录落成盘上 64 B 固定格式（chunk_handoff_internal.h 的布局）。 */
        uint8_t rec[STFS_CH_APPROVAL_RECORD_BYTES];
        int32_t rc = stfs_ch_approval_encode(&a, rec, (uint32_t)sizeof(rec));
        FILE *rf;
        if (rc != STFS_CH_OK) {
            printf("APPROVAL-RECORD file=%s ok=0 rc=%d\n", rec_path, (int)rc);
            return 2;
        }
        rf = fopen(rec_path, "wb");
        if (rf == NULL) { printf("APPROVAL-RECORD file=%s ok=0 open-failed\n", rec_path); return 2; }
        if (fwrite(rec, 1u, sizeof(rec), rf) != sizeof(rec) || fclose(rf) != 0) {
            printf("APPROVAL-RECORD file=%s ok=0 write-failed\n", rec_path);
            return 2;
        }
        printf("APPROVAL-RECORD file=%s bytes=%u ok=1\n", rec_path, (unsigned)sizeof(rec));
    }
    return 0;
}

/* task-241：verify-record FILE —— 读回盘上 64 B 批准记录，解码并校验（结构 + 字段 CRC）。 */
static int cmd_verify_record(int argc, char **argv)
{
    const char *path = NULL;
    FILE *fp;
    uint8_t buf[STFS_CH_APPROVAL_RECORD_BYTES + 1u];
    size_t got;
    stfs_ch_approval_t a;
    int32_t rc;
    int i;

    for (i = 0; i < argc; i++) {
        if (path == NULL) { path = argv[i]; }
        else { printf("usage: ch_probe verify-record FILE\n"); return 2; }
    }
    if (path == NULL) { printf("usage: ch_probe verify-record FILE\n"); return 2; }
    fp = fopen(path, "rb");
    if (fp == NULL) { printf("RECORD file=%s bytes=0 ok=0 reason=open-failed\n", path); return 2; }
    got = fread(buf, 1u, sizeof(buf), fp);
    fclose(fp);
    rc = stfs_ch_approval_decode(buf, (uint32_t)got, &a);
    if (rc != STFS_CH_OK) {
        printf("RECORD file=%s bytes=%u ok=0 rc=%d reason=%s\n", path, (unsigned)got, (int)rc,
               (rc == STFS_CH_ERR_RECORD_CORRUPT) ? "corrupt" : "stale");
        return 1;
    }
    printf("RECORD file=%s bytes=%u ok=1 job=%016llx src_size=%u src_crc32c=%08x src_fnv1a=%08x ",
           path, (unsigned)got, (unsigned long long)a.job_id, (unsigned)a.src_size,
           (unsigned)a.src_crc32c, (unsigned)a.src_fnv1a);
    printf("approver=%u approved_at_ms=%llu approved=%u record_crc32c=%08x\n",
           (unsigned)a.approver_id, (unsigned long long)a.approved_at_ms,
           (unsigned)a.approved, (unsigned)a.record_crc32c);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: ch_probe sched-bench [opts] | ch_probe handoff FILE | ch_probe approve FILE [--job N] [--approver N] [--at MS] [--record FILE] | ch_probe verify-record FILE\n");
        return 2;
    }
    if (strcmp(argv[1], "sched-bench") == 0) {
        return cmd_sched_bench(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "handoff") == 0 && argc >= 3) {
        return cmd_handoff(argv[2]);
    }
    if (strcmp(argv[1], "approve") == 0) {
        return cmd_approve(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "verify-record") == 0 && argc >= 3) {
        return cmd_verify_record(argc - 2, argv + 2);
    }
    printf("usage: ch_probe sched-bench [opts] | ch_probe handoff FILE | ch_probe approve FILE [--job N] [--approver N] [--at MS] [--record FILE] | ch_probe verify-record FILE\n");
    return 2;
}
