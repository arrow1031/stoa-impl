/*
 * write_durability.c — 包 20 用户态写块的「落介质」判据 + 读数夹具（Windows）
 * ============================================================================
 *
 * 为什么有它：safepath_platform_user.c 的写路径以前只完成 WriteFile（系统缓存），
 * 注释却写「写后显式提交」⇒ 上层把「写回 0」当成「已在介质上」。本夹具只做两件事：
 *
 *   ① assert：同一个写块、两种调用形状的**语义判据**
 *        · 单笔写：返回前恰好一次提交；
 *        · 批量写：批量内 0 次提交，batch_end 恰好一次；无脏写时 0 次；
 *        · 嵌套 / 无 begin 的 end / 关设备时批量未收尾；
 *        · 环境变量只读一次（写路径 0 次 getenv）；
 *        · STFS_SP_DURABILITY=off ⇒ 零提交（旧行为）。
 *      计数用库里的 STFS_SP_TEST_HOOKS 只计数钩子（不改变行为）。
 *
 *   ② bench：四种调用形状的墙钟读数 + 写次数 + 磁盘层写入字节
 *        · 1 笔 / 64 KiB / 4 MiB / 一批 32 笔；
 *        · 写次数 = GetProcessIoCounters().WriteOperationCount（WriteFile 次数）；
 *        · 磁盘层字节 = IOCTL_DISK_PERFORMANCE 的 BytesWritten（设备确实收到的字节，
 *          用来证明「快不是靠没落盘」；未验证掉电）。
 *
 * 构建（zig；见 20/README.md 的「写落介质」一节）：
 *   zig cc -std=c11 -O2 -DSTFS_SP_TEST_HOOKS -I<20 包> -I<fs-api-design> \
 *       test/write_durability.c safepath_platform_user.c -o build/write_durability.exe
 *
 * 运行：
 *   write_durability.exe assert <镜像文件>
 *   write_durability.exe bench  <镜像文件>
 * 旧行为对照：设 STFS_SP_DURABILITY=off 再跑（同一二进制，无编译期分支）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define _CRT_SECURE_NO_WARNINGS 1
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "safepath.h"

/* 头文件声明等提案批准后再落；夹具先自带声明。 */
stfs_status_t stfs_sp_user_write_batch_begin(void);
stfs_status_t stfs_sp_user_write_batch_end(void);

/* ---- 库内只计数钩子（-DSTFS_SP_TEST_HOOKS） ---- */
static unsigned g_getenv_calls;
static unsigned g_commit_calls;

char *stfs_sp_test_getenv(const char *name)
{
    g_getenv_calls += 1u;
    return getenv(name);
}

void stfs_sp_test_commit_hook(void)
{
    g_commit_calls += 1u;
}

/* ---- 磁盘层计数器（设备收到的字节；需要管理员打开卷） ---- */
#define STFS_TEST_IOCTL_DISK_PERFORMANCE 0x00070020u

typedef struct stfs_test_disk_perf {
    LONG64 BytesRead;
    LONG64 BytesWritten;
    LONG64 ReadTime;
    LONG64 WriteTime;
    LONG64 IdleTime;
    DWORD  ReadCount;
    DWORD  WriteCount;
    DWORD  QueueDepth;
    DWORD  SplitCount;
    LONG64 QueryTime;
    DWORD  StorageDeviceNumber;
    WCHAR  StorageManagerName[8];
} stfs_test_disk_perf_t;

static HANDLE g_volume = INVALID_HANDLE_VALUE;

static int disk_open(const char *image_path)
{
    char volume[8];

    if (image_path[0] == '\0' || image_path[1] != ':') {
        return 0;
    }
    volume[0] = '\\';
    volume[1] = '\\';
    volume[2] = '.';
    volume[3] = '\\';
    volume[4] = image_path[0];
    volume[5] = ':';
    volume[6] = '\0';
    g_volume = CreateFileA(volume, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    return g_volume != INVALID_HANDLE_VALUE;
}

static int disk_query(uint64_t *out_bytes, uint32_t *out_writes)
{
    stfs_test_disk_perf_t dp;
    DWORD got = 0u;

    if (g_volume == INVALID_HANDLE_VALUE) {
        return 0;
    }
    memset(&dp, 0, sizeof(dp));
    if (!DeviceIoControl(g_volume, STFS_TEST_IOCTL_DISK_PERFORMANCE, NULL, 0u,
                         &dp, (DWORD)sizeof(dp), &got, NULL)) {
        return 0;
    }
    *out_bytes = (uint64_t)dp.BytesWritten;
    *out_writes = dp.WriteCount;
    return 1;
}

static uint64_t proc_write_ops(void)
{
    IO_COUNTERS c;

    memset(&c, 0, sizeof(c));
    if (!GetProcessIoCounters(GetCurrentProcess(), &c)) {
        return 0u;
    }
    return (uint64_t)c.WriteOperationCount;
}

/* ---- 夹具 ---- */
#define TEST_IMAGE_BYTES (64ull << 20)
#define TEST_SECTOR_SIZE 512u
#define MAX_REPS 64u

static uint8_t g_big[4u << 20];    /* 4 MiB 单笔载荷 */
static uint8_t g_chunk[64u << 10]; /* 64 KiB 单笔 / 批量单笔载荷 */

static void fill_pattern(uint8_t *buf, size_t n, uint8_t seed)
{
    size_t i;

    for (i = 0; i < n; i++) {
        buf[i] = (uint8_t)(seed + (uint8_t)(i * 7u));
    }
}

static int prepare_image(const char *path)
{
    HANDLE h;
    LARGE_INTEGER size;

    h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    size.QuadPart = (LONGLONG)TEST_IMAGE_BYTES;
    if (!SetFilePointerEx(h, size, NULL, FILE_BEGIN) || !SetEndOfFile(h)) {
        (void)CloseHandle(h);
        return 0;
    }
    (void)CloseHandle(h);
    return 1;
}

static const char *mode_name(void)
{
    const char *e = getenv("STFS_SP_DURABILITY");

    if (e != NULL && (strcmp(e, "1") == 0 || strcmp(e, "on") == 0 ||
                      strcmp(e, "yes") == 0 || strcmp(e, "true") == 0)) {
        return "on";
    }
    return "off";
}

/* ==========================================================================
 * ① assert：语义判据
 * ========================================================================== */
static int g_checks;
static int g_fails;

#define ACHECK(cond, what) do { \
    g_checks += 1; \
    if (!(cond)) { \
        g_fails += 1; \
        printf("FAIL %s (line %d)\n", (what), __LINE__); \
    } \
} while (0)

static int run_assert(const char *path)
{
    stfs_sp_user_ctx_t ctx;
    stfs_sp_device_t dev;
    stfs_handle_t handle = STFS_HANDLE_INVALID;
    uint32_t done = 0u;
    uint32_t timed_out = 0u;
    stfs_status_t rc;
    unsigned base_commit;
    unsigned i;

    fill_pattern(g_chunk, sizeof(g_chunk), 0x11u);
    rc = stfs_sp_user_open(path, &ctx, &dev, &handle);
    ACHECK(rc == STFS_OK, "open");
    if (rc != STFS_OK) {
        return 1;
    }
    ACHECK(g_getenv_calls == 1u, "env read once (at open)");

    if (strcmp(mode_name(), "off") == 0) {
        /* 开关回退：同一写块的两种形状都**零提交**（逐字旧行为）。 */
        base_commit = g_commit_calls;
        rc = dev.write_sectors(&dev, 0u, 1u, g_chunk, 30000u, &done, &timed_out);
        ACHECK(rc == STFS_OK, "off single rc");
        ACHECK(g_commit_calls == base_commit, "off single commits 0");
        ACHECK(g_getenv_calls == 1u, "off env read once");
        ACHECK(stfs_sp_user_write_batch_begin() == STFS_OK, "off begin");
        for (i = 0u; i < 32u; i++) {
            rc = dev.write_sectors(&dev, 2048u + i, 1u, g_chunk, 30000u, &done,
                                    &timed_out);
            ACHECK(rc == STFS_OK, "off batch rc");
        }
        ACHECK(g_commit_calls == base_commit, "off batch holds 0");
        ACHECK(stfs_sp_user_write_batch_end() == STFS_OK, "off end");
        ACHECK(g_commit_calls == base_commit, "off batch commits 0");
        ACHECK(stfs_sp_user_write_batch_end() == STFS_ERR_INVALID_ARG,
               "off end without begin rejected");
        ACHECK(stfs_sp_user_write_batch_begin() == STFS_OK, "off close-batch begin");
        rc = dev.write_sectors(&dev, 3000u, 1u, g_chunk, 30000u, &done, &timed_out);
        ACHECK(rc == STFS_OK, "off close-batch write rc");
        ACHECK(stfs_sp_user_close(handle) == STFS_OK, "off close rc");
        ACHECK(g_commit_calls == base_commit, "off close commits 0");
        printf("ASSERT mode=%s checks=%d fails=%d getenv=%u commits=%u\n",
               mode_name(), g_checks, g_fails, g_getenv_calls, g_commit_calls);
        return g_fails == 0 ? 0 : 1;
    }

    base_commit = g_commit_calls;

    /* ① 单笔形状：返回前恰好一次提交。 */
    rc = dev.write_sectors(&dev, 0u, 1u, g_chunk, 30000u, &done, &timed_out);
    ACHECK(rc == STFS_OK, "single rc");
    ACHECK(done == 1u, "single sectors_done");
    ACHECK(g_commit_calls - base_commit == 1u, "single commits exactly 1");
    ACHECK(g_getenv_calls == 1u, "env read once (at open)");

    /* ② 再写 32 笔（单笔形状）⇒ 提交 32 次；环境变量仍只读过 1 次。 */
    base_commit = g_commit_calls;
    for (i = 0u; i < 32u; i++) {
        rc = dev.write_sectors(&dev, 4096u + i, 1u, g_chunk, 30000u, &done, &timed_out);
        ACHECK(rc == STFS_OK, "single-32 rc");
    }
    ACHECK(g_commit_calls - base_commit == 32u, "single-32 commits 32");
    ACHECK(g_getenv_calls == 1u, "write path 0 getenv");

    /* ③ 批量形状：批量内 0 次提交；batch_end 恰好一次。 */
    base_commit = g_commit_calls;
    rc = stfs_sp_user_write_batch_begin();
    ACHECK(rc == STFS_OK, "batch begin");
    for (i = 0u; i < 32u; i++) {
        rc = dev.write_sectors(&dev, 8192u + i, 128u, g_chunk, 30000u, &done, &timed_out);
        ACHECK(rc == STFS_OK, "batch rc");
    }
    ACHECK(g_commit_calls - base_commit == 0u, "batch holds commit until end");
    rc = stfs_sp_user_write_batch_end();
    ACHECK(rc == STFS_OK, "batch end");
    ACHECK(g_commit_calls - base_commit == 1u, "batch end commits exactly 1");

    /* ④ 没有脏写的批量：end 不调提交（0 是合法事实）。 */
    base_commit = g_commit_calls;
    ACHECK(stfs_sp_user_write_batch_begin() == STFS_OK, "empty batch begin");
    ACHECK(stfs_sp_user_write_batch_end() == STFS_OK, "empty batch end");
    ACHECK(g_commit_calls == base_commit, "empty batch commits 0");

    /* ⑤ 嵌套：最外层 end 才是屏障。 */
    base_commit = g_commit_calls;
    ACHECK(stfs_sp_user_write_batch_begin() == STFS_OK, "nest begin 1");
    ACHECK(stfs_sp_user_write_batch_begin() == STFS_OK, "nest begin 2");
    rc = dev.write_sectors(&dev, 9000u, 1u, g_chunk, 30000u, &done, &timed_out);
    ACHECK(rc == STFS_OK, "nest write rc");
    ACHECK(stfs_sp_user_write_batch_end() == STFS_OK, "nest end 2");
    ACHECK(g_commit_calls == base_commit, "inner end no commit");
    ACHECK(stfs_sp_user_write_batch_end() == STFS_OK, "nest end 1");
    ACHECK(g_commit_calls - base_commit == 1u, "outer end commits 1");

    /* ⑥ 没有 begin 的 end：明确拒绝，不静默成功。 */
    ACHECK(stfs_sp_user_write_batch_end() == STFS_ERR_INVALID_ARG,
           "end without begin rejected");

    /* ⑦ 关设备时批量未收尾：关之前必须提交。 */
    base_commit = g_commit_calls;
    ACHECK(stfs_sp_user_write_batch_begin() == STFS_OK, "close-batch begin");
    rc = dev.write_sectors(&dev, 10000u, 1u, g_chunk, 30000u, &done, &timed_out);
    ACHECK(rc == STFS_OK, "close-batch write rc");
    ACHECK(g_commit_calls == base_commit, "close-batch no commit yet");
    rc = stfs_sp_user_close(handle);
    ACHECK(rc == STFS_OK, "close rc");
    ACHECK(g_commit_calls - base_commit == 1u, "close commits pending batch");


    printf("ASSERT mode=%s checks=%d fails=%d getenv=%u commits=%u\n",
           mode_name(), g_checks, g_fails, g_getenv_calls, g_commit_calls);
    return g_fails == 0 ? 0 : 1;
}

/* ==========================================================================
 * ② bench：四种调用形状
 * ========================================================================== */
static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;

    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static double percentile(double *v, unsigned n, double p)
{
    unsigned idx;

    if (n == 0u) {
        return 0.0;
    }
    idx = (unsigned)(p * (double)(n - 1u) + 0.5);
    return v[idx];
}

typedef struct stfs_test_shape {
    const char *name;
    uint64_t    lba0;
    uint32_t    sectors;   /* 单笔扇区数 */
    uint32_t    calls;     /* 1 = 单笔；>1 = 批量 */
    uint32_t    reps;
} stfs_test_shape_t;

static int run_bench(const char *path)
{
    stfs_sp_user_ctx_t ctx;
    stfs_sp_device_t dev;
    stfs_handle_t handle = STFS_HANDLE_INVALID;
    LARGE_INTEGER freq;
    HANDLE flush_h;
    int have_disk;
    int off = (strcmp(mode_name(), "off") == 0);
    const stfs_test_shape_t shapes[] = {
        { "1x512B",        0ull,     1u,    1u, 50u },
        { "64KiB",         4096ull,  128u,  1u, 40u },
        { "4MiB",          16384ull, 8192u, 1u, 8u },
        { "batch32x64KiB", 32768ull, 128u, 32u, 8u }
    };
    unsigned s;

    fill_pattern(g_big, sizeof(g_big), 0x5Au);
    fill_pattern(g_chunk, sizeof(g_chunk), 0xA5u);

    if (stfs_sp_user_open(path, &ctx, &dev, &handle) != STFS_OK) {
        printf("BENCH open FAILED\n");
        return 1;
    }
    flush_h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    have_disk = disk_open(path);
    QueryPerformanceFrequency(&freq);

    for (s = 0u; s < (unsigned)(sizeof(shapes) / sizeof(shapes[0])); s++) {
        const stfs_test_shape_t *sp = &shapes[s];
        double us[MAX_REPS];
        uint64_t dev_bytes[MAX_REPS];
        uint64_t write_ops[MAX_REPS];
        uint32_t dev_writes[MAX_REPS];
        double total_us = 0.0;
        unsigned r;
        unsigned commits_total;
        unsigned base;
        uint64_t payload = (uint64_t)sp->sectors * TEST_SECTOR_SIZE;
        uint32_t done = 0u;
        uint32_t timed_out = 0u;
        uint32_t k;
        stfs_status_t rc = STFS_OK;

        if (sp->reps > MAX_REPS) { return 1; }

        /* 预热一笔（不计时）：分配簇 / 触发首次 getenv / 缓存进稳态。 */
        if (sp->calls == 1u) {
            (void)dev.write_sectors(&dev, sp->lba0, sp->sectors, g_big, 60000u,
                                    &done, &timed_out);
        } else {
            (void)stfs_sp_user_write_batch_begin();
            for (k = 0u; k < sp->calls; k++) {
                (void)dev.write_sectors(&dev, sp->lba0 + (uint64_t)k * sp->sectors,
                                        sp->sectors, g_chunk, 60000u, &done, &timed_out);
            }
            (void)stfs_sp_user_write_batch_end();
        }
        if (off && flush_h != INVALID_HANDLE_VALUE) {
            (void)FlushFileBuffers(flush_h);
        }

        base = g_commit_calls;
        for (r = 0u; r < sp->reps; r++) {
            LARGE_INTEGER t0;
            LARGE_INTEGER t1;
            uint64_t p0 = 0u;
            uint64_t p1 = 0u;
            uint32_t w0 = 0u;
            uint32_t w1 = 0u;
            uint64_t io0;
            uint64_t io1;

            if (off && flush_h != INVALID_HANDLE_VALUE) {
                (void)FlushFileBuffers(flush_h);   /* 每笔前清缓存：与 on 同起点 */
            }
            (void)disk_query(&p0, &w0);
            io0 = proc_write_ops();
            QueryPerformanceCounter(&t0);
            if (sp->calls == 1u) {
                rc = dev.write_sectors(&dev, sp->lba0, sp->sectors, g_big, 60000u,
                                       &done, &timed_out);
            } else {
                rc = stfs_sp_user_write_batch_begin();
                for (k = 0u; k < sp->calls; k++) {
                    rc = dev.write_sectors(&dev, sp->lba0 + (uint64_t)k * sp->sectors,
                                           sp->sectors, g_chunk, 60000u, &done,
                                           &timed_out);
                }
                if (rc == STFS_OK) {
                    rc = stfs_sp_user_write_batch_end();
                }
            }
            QueryPerformanceCounter(&t1);
            io1 = proc_write_ops();
            (void)disk_query(&p1, &w1);
            if (rc != STFS_OK) {
                printf("BENCH %s rc=%d\n", sp->name, (int)rc);
            }
            us[r] = (double)(t1.QuadPart - t0.QuadPart) * 1000000.0 /
                    (double)freq.QuadPart;
            total_us += us[r];
            dev_bytes[r] = (p1 >= p0) ? (p1 - p0) : 0u;
            dev_writes[r] = (w1 >= w0) ? (w1 - w0) : 0u;
            write_ops[r] = (io1 >= io0) ? (io1 - io0) : 0u;
        }
        commits_total = g_commit_calls - base;

        qsort(us, sp->reps, sizeof(us[0]), cmp_double);
        {
            unsigned a;
            for (a = 0u; a < sp->reps; a++) {
                unsigned b;
                for (b = a + 1u; b < sp->reps; b++) {
                    if (dev_bytes[b] < dev_bytes[a]) {
                        uint64_t t = dev_bytes[a];
                        dev_bytes[a] = dev_bytes[b];
                        dev_bytes[b] = t;
                    }
                    if (write_ops[b] < write_ops[a]) {
                        uint64_t t2 = write_ops[a];
                        write_ops[a] = write_ops[b];
                        write_ops[b] = t2;
                    }
                    if (dev_writes[b] < dev_writes[a]) {
                        uint32_t t3 = dev_writes[a];
                        dev_writes[a] = dev_writes[b];
                        dev_writes[b] = t3;
                    }
                }
            }
        }

        printf("BENCH mode=%s shape=%s reps=%u calls=%u payload=%llu "
               "commits_total=%u commits_per_op=%u wall_med_us=%.1f "
               "wall_p95_us=%.1f total_ms=%.1f writefile_ops_med=%llu "
               "dev_bytes_med=%llu dev_writes_med=%u disk=%d\n",
               mode_name(), sp->name, sp->reps, sp->calls,
               (unsigned long long)payload,
               commits_total, sp->reps ? commits_total / sp->reps : 0u,
               percentile(us, sp->reps, 0.5),
               percentile(us, sp->reps, 0.95),
               total_us / 1000.0,
               (unsigned long long)(sp->reps ? write_ops[sp->reps / 2u] : 0u),
               (unsigned long long)(sp->reps ? dev_bytes[sp->reps / 2u] : 0u),
               sp->reps ? dev_writes[sp->reps / 2u] : 0u,
               have_disk);
    }

    printf("GETENV_CALLS=%u\n", g_getenv_calls);
    if (flush_h != INVALID_HANDLE_VALUE) {
        (void)CloseHandle(flush_h);
    }
    (void)stfs_sp_user_close(handle);
    if (g_volume != INVALID_HANDLE_VALUE) {
        (void)CloseHandle(g_volume);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *cmd;
    const char *path;

    if (argc < 3) {
        printf("usage: %s assert|bench <image-file>\n", argv[0]);
        return 2;
    }
    cmd = argv[1];
    path = argv[2];
    if (!prepare_image(path)) {
        printf("prepare image FAILED: %s (err=%lu)\n", path, GetLastError());
        return 2;
    }
    if (strcmp(cmd, "assert") == 0) {
        return run_assert(path);
    }
    if (strcmp(cmd, "bench") == 0) {
        return run_bench(path);
    }
    printf("unknown command: %s\n", cmd);
    return 2;
}
