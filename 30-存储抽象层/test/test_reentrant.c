/*
 * test_reentrant.c — Step D0 取证：30 可重入簇写/读（调用方 scratch）
 * ============================================================================
 * 归属：开发包 `30-存储抽象层` test/（对应 storage.c「Step D0」一节）。
 *
 * 本文件证明五件事：
 *   ① 语义等价：新入口 FRESH / EXISTING 的盘上字节与旧 headed 入口逐字节一致
 *      （含封簇 CRC、零底/RMW、老内容损坏 ⇒ CORRUPT）；
 *   ② 共享状态零触碰：不读写 ctx->cluster_scratch / ctx->unwritten[] / 写窗口 /
 *      ctx->stats / 全局诊断计数 / 坏道位图（写窗口开着时旧路径被缓冲、新入口直接落盘）；
 *   ③ 并发出错为零：4 线程 × 64 次同卷并发 FRESH / EXISTING 写，逐簇校验内容，
 *      且共享 scratch / stats / unwritten / 写窗口读数全程不变；
 *   ④ 失败回收：介质类/写保护类写失败、读失败返回正确错误码与 out 位置，预留簇
 *      可被重新写入覆盖且不残留脏内容；既有数据簇逐字节不变；重挂载（新 ctx）后
 *      无残留未写标记、旧数据可读；
 *   ⑤ 入口边界：NULL/短 scratch、非法 mode/verify、越界、只读卷、结构尺寸门。
 *
 * 计数接口：由 test_main.c 的 run_test() 调 stfs_test_reentrant_run() 回填。
 * SPDX-License-Identifier: Apache-2.0
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "test_device.h"
#include "storage_internal.h"
#include "safepath.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
typedef CRITICAL_SECTION rx_lock_t;
static void rx_lock_init(rx_lock_t *l) { InitializeCriticalSection(l); }
static void rx_lock_destroy(rx_lock_t *l) { DeleteCriticalSection(l); }
static void rx_lock(rx_lock_t *l) { EnterCriticalSection(l); }
static void rx_unlock(rx_lock_t *l) { LeaveCriticalSection(l); }
typedef HANDLE rx_thread_t;
typedef DWORD (WINAPI *rx_thread_fn)(LPVOID);
static int rx_thread_start(rx_thread_t *t, rx_thread_fn fn, void *arg)
{
    *t = CreateThread(NULL, 0, fn, arg, 0, NULL);
    return (*t != NULL) ? 0 : -1;
}
static void rx_thread_join(rx_thread_t t) { (void)WaitForSingleObject(t, INFINITE); (void)CloseHandle(t); }
#  define RX_THREAD_RET DWORD WINAPI
#  define RX_THREAD_RETVAL return 0u
#else
#  include <pthread.h>
typedef pthread_mutex_t rx_lock_t;
static void rx_lock_init(rx_lock_t *l) { (void)pthread_mutex_init(l, NULL); }
static void rx_lock_destroy(rx_lock_t *l) { (void)pthread_mutex_destroy(l); }
static void rx_lock(rx_lock_t *l) { (void)pthread_mutex_lock(l); }
static void rx_unlock(rx_lock_t *l) { (void)pthread_mutex_unlock(l); }
typedef pthread_t rx_thread_t;
typedef void *(*rx_thread_fn)(void *);
static int rx_thread_start(rx_thread_t *t, rx_thread_fn fn, void *arg)
{
    return pthread_create(t, NULL, fn, arg);
}
static void rx_thread_join(rx_thread_t t) { (void)pthread_join(t, NULL); }
#  define RX_THREAD_RET void *
#  define RX_THREAD_RETVAL return NULL
#endif

/* ------------------------------------------------------------------ */
/* 计数与夹具（线程安全 RAM 设备：可注入失败 + 计数）                  */
/* ------------------------------------------------------------------ */

static int g_rx_checks;
static int g_rx_fails;

static void rcheck(int cond, const char *what)
{
    g_rx_checks++;
    if (!cond) {
        g_rx_fails++;
        printf("    FAIL %s\n", what);
    }
}

#define RX_CLUSTER_SIZE 4096u
#define RX_PAYLOAD (RX_CLUSTER_SIZE - STFS_STORAGE_CLUSTER_HEAD_BYTES)
#define RX_SCRATCH_BYTES 65536u
#define RX_CACHE_BYTES (STFS_ST_BITMAP_CACHE_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES)

#define RX_FAIL_TIMEOUT 0u
#define RX_FAIL_WRITE_PROTECT 1u
#define RX_FAIL_GENERIC 2u

typedef struct rx_dev {
    stfs_sp_device_t sp;
    uint8_t *image;
    uint64_t sectors;
    rx_lock_t lock;
    uint64_t read_calls;
    uint64_t write_calls;
    uint32_t fail_next_reads;
    uint32_t fail_next_writes;
    uint32_t read_fail_mode;
    uint32_t write_fail_mode;
} rx_dev_t;

typedef struct rx_fx {
    rx_dev_t dev;
    stfs_st_context_t ctx;
    stfs_handle_t h;
    uint32_t reserved0;
    _Alignas(8) uint8_t cache[RX_CACHE_BYTES];
    uint8_t scratch[RX_SCRATCH_BYTES];
    uint8_t buf[RX_SCRATCH_BYTES];
    uint8_t buf2[RX_SCRATCH_BYTES];
} rx_fx_t;

static rx_fx_t g_rx;

static stfs_status_t rx_fail_rc(uint32_t mode)
{
    if (mode == RX_FAIL_WRITE_PROTECT) { return STFS_ERR_ACCESS_DENIED; }
    if (mode == RX_FAIL_GENERIC) { return STFS_ERR_NOT_READY; }
    return STFS_ERR_TIMEOUT;
}

static stfs_status_t rx_io(stfs_sp_device_t *sp, uint64_t lba, uint32_t count,
                           uint8_t *buf, uint32_t timeout_ms, uint32_t *sectors_done,
                           uint32_t *timed_out, int is_write)
{
    rx_dev_t *d = (rx_dev_t *)sp->cookie;
    stfs_status_t rc = STFS_OK;
    int fail = 0;
    uint32_t mode = 0u;

    (void)timeout_ms;
    *sectors_done = 0u;
    *timed_out = 0u;
    rx_lock(&d->lock);
    if (is_write != 0) { d->write_calls++; } else { d->read_calls++; }
    if (lba >= d->sectors || (uint64_t)count > d->sectors - lba) {
        rc = STFS_ERR_INVALID_ARG;
    } else {
        if (is_write != 0) {
            if (d->fail_next_writes > 0u) { d->fail_next_writes--; fail = 1; mode = d->write_fail_mode; }
        } else {
            if (d->fail_next_reads > 0u) { d->fail_next_reads--; fail = 1; mode = d->read_fail_mode; }
        }
        if (fail != 0) {
            rc = rx_fail_rc(mode);
            if (mode == RX_FAIL_TIMEOUT) { *timed_out = 1u; }
        } else {
            if (is_write != 0) {
                memcpy(d->image + (size_t)lba * 512u, buf, (size_t)count * 512u);
            } else {
                memcpy(buf, d->image + (size_t)lba * 512u, (size_t)count * 512u);
            }
            *sectors_done = count;
        }
    }
    rx_unlock(&d->lock);
    return rc;
}

static stfs_status_t rx_read(stfs_sp_device_t *sp, uint64_t lba, uint32_t count,
                             uint8_t *buf, uint32_t timeout_ms, uint32_t *sectors_done,
                             uint32_t *timed_out)
{
    return rx_io(sp, lba, count, buf, timeout_ms, sectors_done, timed_out, 0);
}

static stfs_status_t rx_write(stfs_sp_device_t *sp, uint64_t lba, uint32_t count,
                              const uint8_t *buf, uint32_t timeout_ms, uint32_t *sectors_done,
                              uint32_t *timed_out)
{
    return rx_io(sp, lba, count, (uint8_t *)(void *)buf, timeout_ms, sectors_done, timed_out, 1);
}

static stfs_status_t rx_capacity(stfs_sp_device_t *sp, uint64_t *out_sectors)
{
    rx_dev_t *d = (rx_dev_t *)sp->cookie;
    *out_sectors = d->sectors;
    return STFS_OK;
}

static int rx_dev_init(rx_dev_t *d, uint64_t sectors)
{
    memset(d, 0, sizeof(*d));
    d->image = (uint8_t *)malloc((size_t)sectors * 512u);
    if (d->image == NULL) { return 0; }
    memset(d->image, 0, (size_t)sectors * 512u);
    rx_lock_init(&d->lock);
    d->sectors = sectors;
    d->sp.struct_size = (uint32_t)sizeof(stfs_sp_device_t);
    d->sp.flags = 0u;
    d->sp.magic = STFS_SP_DEVICE_MAGIC;
    d->sp.cookie = d;
    d->sp.read_sectors = rx_read;
    d->sp.write_sectors = rx_write;
    d->sp.capacity_sectors = rx_capacity;
    return 1;
}

static void rx_dev_free(rx_dev_t *d)
{
    if (d->image != NULL) { free(d->image); d->image = NULL; }
    rx_lock_destroy(&d->lock);
}

static int rx_open_ctx(rx_fx_t *fx, uint32_t flags)
{
    memset(&fx->ctx, 0, sizeof(fx->ctx));
    memset(fx->cache, 0, sizeof(fx->cache));
    fx->ctx.safe.struct_size = (uint32_t)sizeof(fx->ctx.safe);
    fx->ctx.safe.cluster_size = RX_CLUSTER_SIZE;
    fx->ctx.safe.device = (stfs_handle_t)(uintptr_t)&fx->dev.sp;
    fx->ctx.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    fx->ctx.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    fx->ctx.struct_size = (uint32_t)sizeof(fx->ctx);
    fx->ctx.flags = flags;
    fx->ctx.geometry.struct_size = (uint32_t)sizeof(fx->ctx.geometry);
    fx->ctx.geometry.cluster_size = RX_CLUSTER_SIZE;
    fx->ctx.cache_slots = STFS_ST_BITMAP_CACHE_SLOTS;
    fx->ctx.cache_memory = fx->cache;
    fx->ctx.cache_bytes = (uint32_t)sizeof(fx->cache);
    fx->ctx.cluster_scratch = fx->scratch;
    fx->ctx.cluster_scratch_bytes = (uint32_t)sizeof(fx->scratch);
    fx->ctx.host.struct_size = (uint32_t)sizeof(fx->ctx.host);
    fx->ctx.host.cookie = &fx->dev;
    return stfs_st_open(&fx->ctx, &fx->h) == STFS_OK ? 1 : 0;
}

static int rx_init(rx_fx_t *fx)
{
    memset(fx->scratch, 0, sizeof(fx->scratch));
    memset(fx->buf, 0, sizeof(fx->buf));
    memset(fx->buf2, 0, sizeof(fx->buf2));
    if (rx_dev_init(&fx->dev, STFS_FX_VOLUME_SECTORS) == 0) { return 0; }
    return rx_open_ctx(fx, 0u);
}

static void rx_close(rx_fx_t *fx)
{
    (void)stfs_st_close(fx->h);
    fx->h = STFS_HANDLE_INVALID;
}

static void rx_dispose(rx_fx_t *fx)
{
    rx_dev_free(&fx->dev);
}

static uint64_t rx_cluster_lba(const rx_fx_t *fx, uint32_t cluster)
{
    uint32_t i;
    for (i = 0u; i < fx->ctx.segment_count; i++) {
        uint64_t base = fx->ctx.segment_cluster_base[i];
        uint64_t n = fx->ctx.segment_cluster_count[i];
        if ((uint64_t)cluster >= base && (uint64_t)cluster < base + n) {
            return fx->ctx.geometry.segments[i].start_lba +
                   ((uint64_t)cluster - base) * fx->ctx.cluster_sectors;
        }
    }
    return 0u;
}

static uint8_t *rx_raw(rx_fx_t *fx, uint32_t cluster)
{
    uint64_t lba = rx_cluster_lba(fx, cluster);
    return fx->dev.image + (size_t)lba * 512u;
}

static int rx_all_byte(const uint8_t *p, uint32_t n, uint8_t v)
{
    uint32_t i;
    for (i = 0u; i < n; i++) { if (p[i] != v) { return 0; } }
    return 1;
}

static void rx_pat(uint8_t *p, uint32_t n, uint8_t seed)
{
    uint32_t i;
    for (i = 0u; i < n; i++) {
        p[i] = (uint8_t)(seed + (uint8_t)(i * 31u) + (uint8_t)(i >> 3));
    }
}

static void rx_io_init(stfs_st_io_result_t *r)
{
    memset(r, 0, sizeof(*r));
    r->struct_size = (uint32_t)sizeof(*r);
}

/* 全局诊断计数器（storage.c 定义；用于证明可重入路径一个都不碰） */
extern unsigned long long stfs_st_dbg_dev_wr_calls;
extern unsigned long long stfs_st_dbg_bad_cluster;
extern unsigned int stfs_st_dbg_bad_site;
extern long stfs_st_dbg_bad_rc;
extern int stfs_st_dbg_n;
extern int stfs_st_dbg_dups;
extern unsigned long long g_stfs_st_wcwin_buffered;
extern unsigned long long g_stfs_st_wcwin_flushed;
extern unsigned long long g_stfs_st_wcwin_runs;
extern unsigned long long g_stfs_st_wcwin_begin_calls;
extern unsigned long long g_stfs_st_wcwin_begin_ok;

/* ------------------------------------------------------------------ */
/* ① FRESH 与旧 headed（未写簇）逐字节等价 + 共享 scratch 不被使用     */
/* ------------------------------------------------------------------ */

static void test_rx_fresh_matches_old(void)
{
    rx_fx_t *fx = &g_rx;
    stfs_st_io_result_t r, ro;
    uint8_t head[8];
    uint8_t data[200];
    uint8_t out[RX_PAYLOAD];
    uint8_t s[RX_CLUSTER_SIZE];
    uint32_t payload;

    rcheck(rx_init(fx), "fresh: init");
    payload = (uint32_t)fx->ctx.payload_bytes;
    rcheck(payload == RX_PAYLOAD, "payload = cluster - 8");
    memset(rx_raw(fx, 8u), 0xEE, RX_CLUSTER_SIZE);
    memset(rx_raw(fx, 9u), 0xEE, RX_CLUSTER_SIZE);
    rx_pat(head, 8u, 0x11u);
    rx_pat(data, 100u, 0x42u);

    /* 旧路径：登记未写 + headed 写（零底） */
    rcheck(stfs_st_mark_unwritten(fx->h, (stfs_cluster_t)8u, 1u) == STFS_OK, "old: mark_unwritten");
    rx_io_init(&ro);
    rcheck(stfs_st_cluster_write_headed(fx->h, (stfs_cluster_t)8u, head, 8u, data, 100u,
                                        (uint32_t)STFS_ST_PURPOSE_NORMAL, &ro) == STFS_OK,
           "old: headed write OK");
    rcheck(ro.bytes_done == 108u && ro.clusters_touched == 1u, "old: out fields");

    /* 共享 scratch 预置哨兵；新入口用调用方私有 scratch */
    memset(fx->scratch, 0x5A, sizeof(fx->scratch));
    memset(s, 0x77, sizeof(s));
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)9u, s, sizeof(s),
                                           head, 8u, data, 100u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_OK,
           "exit: FRESH headed write OK");
    rcheck(r.bytes_done == 108u && r.clusters_touched == 1u, "exit: out bytes/touched");
    rcheck(r.quick_retry == 0u && r.integrity_gap == 0u, "exit: no retry/gap");
    rcheck(r.bad_cluster == STFS_ST_CLUSTER_NONE, "exit: no bad cluster");
    rcheck(memcmp(rx_raw(fx, 9u), rx_raw(fx, 8u), RX_CLUSTER_SIZE) == 0,
           "FRESH disk bytes == old headed unwritten bytes (incl CRC)");
    rcheck(rx_all_byte(fx->scratch, (uint32_t)sizeof(fx->scratch), 0x5Au),
           "shared ctx->cluster_scratch untouched");

    /* 读回：新入口 cluster_read_ex（CRC32C） */
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)9u, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
           "read_ex verify CRC OK");
    rcheck(r.bytes_done == payload, "read_ex bytes_done");
    rcheck(memcmp(out, head, 8u) == 0 && memcmp(out + 8u, data, 100u) == 0,
           "read_ex head/data");
    rcheck(rx_all_byte(out + 108u, payload - 108u, 0x00u), "read_ex uncovered = zeros");

    /* head=NULL/head_len=0 合法（全载荷由 data 给） */
    memset(data, 0x3C, 64u);
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)10u, s, sizeof(s),
                                           NULL, 0u, data, 64u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_OK,
           "FRESH head=NULL/0 OK");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)10u, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
           "read_ex after head=NULL OK");
    rcheck(memcmp(out, data, 64u) == 0 && rx_all_byte(out + 64u, payload - 64u, 0u),
           "head=NULL payload content");

    rx_close(fx);
    rx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* ② EXISTING：RMW 与旧路径逐字节等价；损坏/全零；不读写共享 unwritten */
/* ------------------------------------------------------------------ */

static void test_rx_existing_rmw_matches_old(void)
{
    rx_fx_t *fx = &g_rx;
    stfs_st_io_result_t r;
    uint8_t p[RX_PAYLOAD];
    uint8_t head[8];
    uint8_t data[80];
    uint8_t out[RX_PAYLOAD];
    uint8_t s[RX_CLUSTER_SIZE];
    uint64_t lba13;
    uint32_t payload;
    uint64_t w0, rc0;

    rcheck(rx_init(fx), "existing: init");
    payload = (uint32_t)fx->ctx.payload_bytes;
    rx_pat(p, payload, 0x23u);
    rx_pat(head, 8u, 0x71u);
    rx_pat(data, 80u, 0x55u);

    /* 旧路径：先整簇写实，再 headed 部分写（RMW） */
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write(fx->h, (stfs_cluster_t)10u, p, payload,
                                 (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK,
           "existing: old cluster_write 10");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed(fx->h, (stfs_cluster_t)10u, head, 8u, data, 80u,
                                        (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK,
           "existing: old headed RMW 10");

    /* 新路径：簇 11 同样写实后 EXISTING 部分写 ⇒ 与簇 10 逐字节相同 */
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write(fx->h, (stfs_cluster_t)11u, p, payload,
                                 (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK,
           "existing: old cluster_write 11");
    memset(s, 0, sizeof(s));
    rc0 = fx->dev.read_calls;
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)11u, s, sizeof(s),
                                           head, 8u, data, 80u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_EXISTING, &r) == STFS_OK,
           "existing: ex EXISTING RMW 11");
    rcheck(fx->dev.read_calls == rc0 + 1u, "EXISTING reads old cluster once");
    rcheck(memcmp(rx_raw(fx, 11u), rx_raw(fx, 10u), RX_CLUSTER_SIZE) == 0,
           "EXISTING disk bytes == old headed RMW bytes");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)11u, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
           "read_ex existing OK");
    rcheck(memcmp(out, head, 8u) == 0 && memcmp(out + 8u, data, 80u) == 0 &&
           memcmp(out + 88u, p + 88u, payload - 88u) == 0,
           "EXISTING payload preserves tail");

    /* 损坏簇：EXISTING 必须先读验 ⇒ CORRUPT，且不改盘/不写盘 */
    memset(rx_raw(fx, 13u), 0xFF, RX_CLUSTER_SIZE);
    lba13 = rx_cluster_lba(fx, 13u);
    w0 = fx->dev.write_calls;
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)13u, s, sizeof(s),
                                           head, 8u, data, 80u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_EXISTING, &r) == STFS_ERR_CORRUPT,
           "EXISTING corrupt cluster => CORRUPT (partial)");
    rcheck(r.bad_cluster == 13u && r.bad_lba == lba13, "CORRUPT bad_cluster/bad_lba");
    rcheck(r.crc_expected != r.crc_actual, "CORRUPT crc_expected/actual filled");
    rcheck(fx->dev.write_calls == w0, "CORRUPT: zero device write");
    rcheck(rx_all_byte(rx_raw(fx, 13u), RX_CLUSTER_SIZE, 0xFFu), "CORRUPT: raw untouched");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)13u, s, sizeof(s),
                                           head, 8u, data, (uint32_t)(RX_PAYLOAD - 8u),
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_EXISTING, &r) == STFS_ERR_CORRUPT,
           "EXISTING corrupt cluster => CORRUPT even full payload");
    rcheck(fx->dev.write_calls == w0, "full-payload CORRUPT: zero device write");

    /* 全零簇：旧语义视为未写实（可写） */
    memset(rx_raw(fx, 14u), 0, RX_CLUSTER_SIZE);
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)14u, s, sizeof(s),
                                           head, 8u, data, 80u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_EXISTING, &r) == STFS_OK,
           "EXISTING all-zero cluster OK");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)14u, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
           "read_ex zero-based OK");
    rcheck(memcmp(out, head, 8u) == 0 && memcmp(out + 8u, data, 80u) == 0 &&
           rx_all_byte(out + 88u, payload - 88u, 0u), "zero-base payload");

    /* 不读共享 unwritten 表：磁盘上是合法旧数据 + 共享表误标未写 ⇒ EXISTING 以盘为准，表不动 */
    {
        uint8_t p12[RX_PAYLOAD];
        uint8_t exp[RX_PAYLOAD];
        uint32_t n0;
        rx_pat(p12, payload, 0x66u);
        rx_io_init(&r);
        rcheck(stfs_st_cluster_write(fx->h, (stfs_cluster_t)12u, p12, payload,
                                     (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK,
               "existing: write cluster 12");
        rcheck(stfs_st_mark_unwritten(fx->h, (stfs_cluster_t)12u, 1u) == STFS_OK,
               "existing: mark 12 unwritten (shared table)");
        n0 = fx->ctx.unwritten_n;
        memset(exp, 0, sizeof(exp));
        memcpy(exp, p12, payload);
        memcpy(exp, head, 8u);
        memcpy(exp + 8u, data, 80u);
        rx_io_init(&r);
        rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)12u, s, sizeof(s),
                                               head, 8u, data, 80u,
                                               (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                               STFS_ST_REENT_HEADED_EXISTING, &r) == STFS_OK,
               "EXISTING ignores shared unwritten table");
        rx_io_init(&r);
        rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)12u, s, sizeof(s),
                                       out, (uint32_t)sizeof(out),
                                       (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
               "read_ex 12 OK");
        rcheck(memcmp(out, exp, payload) == 0, "EXISTING used on-disk base, not zero-base");
        rcheck(fx->ctx.unwritten_n == n0 && fx->ctx.unwritten[0].first == 12u &&
               fx->ctx.unwritten[0].count == 1u, "EXISTING left shared unwritten table untouched");
        /* 清理标记走新接口（持锁侧） */
        rcheck(stfs_st_unwritten_consume_range(fx->h, (stfs_cluster_t)12u, 1u) == STFS_OK,
               "consume_range OK");
        rcheck(fx->ctx.unwritten_n == 0u, "consume_range removed mark");
    }

    rx_close(fx);
    rx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* ③ 共享状态隔离：写窗口 / scratch / unwritten / stats / 诊断计数    */
/* ------------------------------------------------------------------ */

static void test_rx_isolation(void)
{
    rx_fx_t *fx = &g_rx;
    stfs_st_io_result_t r;
    stfs_st_stats_t st0;
    uint8_t unw0[sizeof(fx->ctx.unwritten)];
    uint8_t head[8];
    uint8_t data[64];
    uint8_t s[RX_CLUSTER_SIZE];
    uint8_t out[RX_PAYLOAD];
    uint64_t w0, w1;
    unsigned long long dbg0[8];
    uint32_t n0, gap = 0u, quick = 0u;
    uint32_t payload;

    rcheck(rx_init(fx), "iso: init");
    payload = (uint32_t)fx->ctx.payload_bytes;
    rx_pat(head, 8u, 0x21u);
    rx_pat(data, 64u, 0x99u);

    /* 打开写窗口：先证明旧 headed 写确实被缓冲（窗口在工作） */
    stfs_st_write_window_set(1);
    rcheck(stfs_st_write_window_begin(fx->h) == STFS_OK, "iso: write_window_begin");
    w0 = fx->dev.write_calls;
    {
        unsigned long long b0 = g_stfs_st_wcwin_buffered;
        uint8_t ph[8];
        uint8_t pd[64];
        rx_pat(ph, 8u, 0x31u);
        rx_pat(pd, 64u, 0x81u);
        rx_io_init(&r);
        rcheck(stfs_st_cluster_write_headed(fx->h, (stfs_cluster_t)20u, ph, 8u, pd, 64u,
                                            (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK,
               "iso: old headed inside window OK");
        rcheck(fx->dev.write_calls == w0, "iso: old headed buffered (no device write yet)");
        rcheck(g_stfs_st_wcwin_buffered == b0 + 1u, "iso: wcwin buffered +1");
    }

    /* 快照所有共享可变态与全局诊断 */
    memcpy(&st0, &fx->ctx.stats, sizeof(st0));
    memcpy(unw0, fx->ctx.unwritten, sizeof(unw0));
    n0 = fx->ctx.unwritten_n;
    memset(fx->scratch, 0x5A, sizeof(fx->scratch));
    dbg0[0] = stfs_st_dbg_dev_wr_calls;
    dbg0[1] = g_stfs_st_wcwin_buffered;
    dbg0[2] = g_stfs_st_wcwin_flushed;
    dbg0[3] = g_stfs_st_wcwin_runs;
    dbg0[4] = g_stfs_st_wcwin_begin_calls;
    dbg0[5] = g_stfs_st_wcwin_begin_ok;
    dbg0[6] = (unsigned long long)stfs_st_dbg_n;
    dbg0[7] = (unsigned long long)stfs_st_dbg_dups;
    {
        unsigned long long bad0 = stfs_st_dbg_bad_cluster;
        unsigned int site0 = stfs_st_dbg_bad_site;
        long badrc0 = stfs_st_dbg_bad_rc;
        w1 = fx->dev.write_calls;

        rx_io_init(&r);
        rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)21u, s, sizeof(s),
                                               head, 8u, data, 64u,
                                               (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                               STFS_ST_REENT_HEADED_FRESH, &r) == STFS_OK,
               "iso: ex FRESH inside open window OK");
        rcheck(fx->dev.write_calls == w1 + 1u, "iso: ex wrote device immediately (window bypassed)");
        rcheck(g_stfs_st_wcwin_buffered == dbg0[1], "iso: ex not buffered into window");
        rcheck(memcmp(&st0, &fx->ctx.stats, sizeof(st0)) == 0, "iso: ctx->stats untouched");
        rcheck(fx->ctx.unwritten_n == n0 && memcmp(unw0, fx->ctx.unwritten, sizeof(unw0)) == 0,
               "iso: ctx->unwritten[] untouched");
        rcheck(rx_all_byte(fx->scratch, (uint32_t)sizeof(fx->scratch), 0x5Au),
               "iso: ctx->cluster_scratch untouched");
        rcheck(stfs_st_dbg_dev_wr_calls == dbg0[0], "iso: global dev_wr_calls untouched");
        rcheck(g_stfs_st_wcwin_buffered == dbg0[1] && g_stfs_st_wcwin_flushed == dbg0[2] &&
               g_stfs_st_wcwin_runs == dbg0[3] &&
               g_stfs_st_wcwin_begin_calls == dbg0[4] && g_stfs_st_wcwin_begin_ok == dbg0[5],
               "iso: wcwin globals untouched");
        rcheck((unsigned long long)stfs_st_dbg_n == dbg0[6] &&
               (unsigned long long)stfs_st_dbg_dups == dbg0[7], "iso: dbg cluster arrays untouched");
        rcheck(stfs_st_dbg_bad_cluster == bad0 && stfs_st_dbg_bad_site == site0 &&
               stfs_st_dbg_bad_rc == badrc0, "iso: dbg bad globals untouched");
    }

    rcheck(stfs_st_write_window_end(fx->h, &gap, &quick) == STFS_OK, "iso: write_window_end");
    rcheck(g_stfs_st_wcwin_flushed == dbg0[2] + 1u, "iso: only buffered old write flushed at end");
    stfs_st_write_window_set(0);

    /* unwritten 表隔离：ex FRESH 不消费表；随后旧 headed 仍按未写（零底）写并消费 */
    rcheck(stfs_st_mark_unwritten(fx->h, (stfs_cluster_t)25u, 2u) == STFS_OK, "iso: mark 25..26");
    memcpy(unw0, fx->ctx.unwritten, sizeof(unw0));
    n0 = fx->ctx.unwritten_n;
    memcpy(&st0, &fx->ctx.stats, sizeof(st0));
    memset(s, 0x77, sizeof(s));
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)25u, s, sizeof(s),
                                           head, 8u, data, 64u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_OK,
           "iso: ex FRESH on marked cluster OK");
    rcheck(fx->ctx.unwritten_n == n0 && memcmp(unw0, fx->ctx.unwritten, sizeof(unw0)) == 0,
           "iso: ex FRESH did not consume shared unwritten mark");
    rcheck(memcmp(&st0, &fx->ctx.stats, sizeof(st0)) == 0, "iso: stats still untouched");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed(fx->h, (stfs_cluster_t)25u, head, 8u, data, 64u,
                                        (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK,
           "iso: old headed on 25 OK");
    rcheck(fx->ctx.unwritten_n == n0 && fx->ctx.unwritten[0].first == 26u &&
           fx->ctx.unwritten[0].count == 1u, "iso: old headed consumed 25 from shared table");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read(fx->h, (stfs_cluster_t)25u, out, payload,
                                (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
           "iso: read 25 OK");
    rcheck(memcmp(out, head, 8u) == 0 && memcmp(out + 8u, data, 64u) == 0 &&
           rx_all_byte(out + 72u, payload - 72u, 0u), "iso: old path zero-based content");
    rcheck(stfs_st_unwritten_consume_range(fx->h, (stfs_cluster_t)26u, 1u) == STFS_OK,
           "iso: consume 26 OK");
    rcheck(fx->ctx.unwritten_n == 0u, "iso: table empty");
    rcheck(stfs_st_unwritten_consume_range(fx->h, fx->ctx.cluster_count - 1u, 2u) ==
           STFS_ERR_INVALID_ARG, "iso: consume_range rejects out of range");
    rcheck(stfs_st_unwritten_consume_range(fx->h, (stfs_cluster_t)1u, 0u) == STFS_ERR_INVALID_ARG,
           "iso: consume_range rejects zero count");

    rx_close(fx);
    rx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* ④ 失败回收：写失败 / 写保护 / 读失败 / 复用覆盖 / 重挂载           */
/* ------------------------------------------------------------------ */

static void test_rx_failure_and_reclaim(void)
{
    rx_fx_t *fx = &g_rx;
    stfs_st_io_result_t r;
    stfs_st_stats_t st0;
    uint8_t p30[RX_PAYLOAD];
    uint8_t raw30[RX_CLUSTER_SIZE];
    uint8_t head[8];
    uint8_t data[120];
    uint8_t s[RX_CLUSTER_SIZE];
    uint8_t out[RX_PAYLOAD];
    uint64_t w0, lba31;
    uint32_t payload;
    unsigned long long bad0;
    uint8_t unw0[sizeof(fx->ctx.unwritten)];
    uint32_t n0;

    rcheck(rx_init(fx), "fail: init");
    payload = (uint32_t)fx->ctx.payload_bytes;
    rx_pat(p30, payload, 0x37u);
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write(fx->h, (stfs_cluster_t)30u, p30, payload,
                                 (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK,
           "fail: seed cluster 30");
    memcpy(raw30, rx_raw(fx, 30u), RX_CLUSTER_SIZE);
    memset(rx_raw(fx, 31u), 0xEE, RX_CLUSTER_SIZE);
    memset(rx_raw(fx, 32u), 0xEE, RX_CLUSTER_SIZE);
    lba31 = rx_cluster_lba(fx, 31u);
    rx_pat(head, 8u, 0x61u);
    rx_pat(data, 120u, 0x17u);

    /* 介质类写失败：首写 + 快速重试共 2 次设备写；无额外位图/修复写 */
    memset(fx->scratch, 0x5A, sizeof(fx->scratch));
    memcpy(&st0, &fx->ctx.stats, sizeof(st0));
    memcpy(unw0, fx->ctx.unwritten, sizeof(unw0));
    n0 = fx->ctx.unwritten_n;
    bad0 = stfs_st_dbg_bad_cluster;
    fx->dev.fail_next_writes = 16u;
    fx->dev.write_fail_mode = RX_FAIL_TIMEOUT;
    w0 = fx->dev.write_calls;
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)31u, s, sizeof(s),
                                           head, 8u, data, 120u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_TIMEOUT,
           "fail: media write failure => TIMEOUT");
    rcheck(r.bad_cluster == 31u && r.bad_lba == lba31, "fail: out bad_cluster/bad_lba");
    rcheck(r.bytes_done == 0u && r.clusters_touched == 0u, "fail: no bytes/touched on error");
    rcheck(fx->dev.write_calls == w0 + 2u, "fail: exactly first write + one quick retry");
    rcheck(memcmp(rx_raw(fx, 30u), raw30, RX_CLUSTER_SIZE) == 0, "fail: existing cluster 30 intact");
    rcheck(memcmp(&st0, &fx->ctx.stats, sizeof(st0)) == 0, "fail: stats untouched");
    rcheck(fx->ctx.unwritten_n == n0 && memcmp(unw0, fx->ctx.unwritten, sizeof(unw0)) == 0,
           "fail: unwritten table untouched");
    rcheck(rx_all_byte(fx->scratch, (uint32_t)sizeof(fx->scratch), 0x5Au),
           "fail: shared scratch untouched");
    rcheck(stfs_st_dbg_bad_cluster == bad0, "fail: no bad-sector registration side effect");
    rcheck(fx->ctx.write_protected == 0u, "fail: write_protected stayed 0");
    fx->dev.fail_next_writes = 0u;

    /* 复用/回收：失败后的预留簇再次 FRESH 写入 ⇒ 全新内容覆盖，无旧字节残留 */
    {
        uint8_t h2[8];
        uint8_t d2[300];
        rx_pat(h2, 8u, 0xA1u);
        rx_pat(d2, 300u, 0x5Du);
        rx_io_init(&r);
        rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)31u, s, sizeof(s),
                                               h2, 8u, d2, 300u,
                                               (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                               STFS_ST_REENT_HEADED_FRESH, &r) == STFS_OK,
               "reclaim: retry FRESH on failed cluster 31 OK");
        rx_io_init(&r);
        rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)31u, s, sizeof(s),
                                       out, (uint32_t)sizeof(out),
                                       (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
               "reclaim: read_ex 31 OK");
        rcheck(memcmp(out, h2, 8u) == 0 && memcmp(out + 8u, d2, 300u) == 0 &&
               rx_all_byte(out + 308u, payload - 308u, 0u),
               "reclaim: full payload = new head/data/zeros (no stale bytes)");
        rcheck(memcmp(rx_raw(fx, 30u), raw30, RX_CLUSTER_SIZE) == 0, "reclaim: cluster 30 still intact");
    }

    /* 写保护类失败：DEVICE_WRITE_PROTECTED、不填 bad_cluster、不粘 ctx->write_protected */
    fx->dev.fail_next_writes = 16u;
    fx->dev.write_fail_mode = RX_FAIL_WRITE_PROTECT;
    memcpy(&st0, &fx->ctx.stats, sizeof(st0));
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)32u, s, sizeof(s),
                                           head, 8u, data, 120u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) ==
           STFS_ERR_DEVICE_WRITE_PROTECTED, "protect: write => DEVICE_WRITE_PROTECTED");
    rcheck(r.bad_cluster == STFS_ST_CLUSTER_NONE, "protect: no bad_cluster");
    rcheck(fx->ctx.write_protected == 0u, "protect: ctx->write_protected untouched");
    rcheck(memcmp(&st0, &fx->ctx.stats, sizeof(st0)) == 0, "protect: stats untouched");
    fx->dev.fail_next_writes = 0u;

    /* 读失败（EXISTING RMW 前置读）：报错 + 位置，不写盘、不登记坏道 */
    fx->dev.fail_next_reads = 1u;
    fx->dev.read_fail_mode = RX_FAIL_TIMEOUT;
    memcpy(&st0, &fx->ctx.stats, sizeof(st0));
    w0 = fx->dev.write_calls;
    bad0 = stfs_st_dbg_bad_cluster;
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)30u, s, sizeof(s),
                                           head, 8u, data, 120u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_EXISTING, &r) == STFS_ERR_TIMEOUT,
           "readfail: EXISTING read failure => TIMEOUT");
    rcheck(r.bad_cluster == 30u && r.bad_lba == rx_cluster_lba(fx, 30u),
           "readfail: out bad_cluster/bad_lba");
    rcheck(fx->dev.write_calls == w0, "readfail: zero device write (no bad-bitmap flush)");
    rcheck(memcmp(&st0, &fx->ctx.stats, sizeof(st0)) == 0, "readfail: stats untouched");
    rcheck(stfs_st_dbg_bad_cluster == bad0, "readfail: no bad-sector registration side effect");
    rcheck(memcmp(rx_raw(fx, 30u), raw30, RX_CLUSTER_SIZE) == 0, "readfail: cluster 30 intact");
    fx->dev.fail_next_reads = 0u;

    /* 模拟重挂载（同镜像、新 ctx）：无残留未写标记，旧/新簇都可读，重写簇 31 正常 */
    rx_close(fx);
    rcheck(rx_open_ctx(fx, 0u), "remount: reopen ctx on same image");
    rcheck(fx->ctx.unwritten_n == 0u, "remount: unwritten table fresh (empty)");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read(fx->h, (stfs_cluster_t)30u, out, payload,
                                (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
           "remount: old cluster 30 readable+CRC OK");
    rcheck(memcmp(out, p30, payload) == 0, "remount: old cluster 30 bytes intact");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)31u, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
           "remount: reclaimed cluster 31 readable+CRC OK");
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)31u, s, sizeof(s),
                                           head, 8u, data, 120u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_OK,
           "remount: FRESH rewrite cluster 31 OK");

    rx_close(fx);
    rx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* ⑤ 并发：4 线程 × 64 次（FRESH + EXISTING RMW），同卷同 ctx 不同簇  */
/* ------------------------------------------------------------------ */

#define RX_THREADS 4u
#define RX_ITERS 64u
#define RX_BASE_FRESH 100u
#define RX_BASE_RMW 400u

typedef struct rx_arg {
    rx_fx_t *fx;
    uint32_t tid;
    uint32_t phase;   /* 0 = FRESH，1 = EXISTING RMW */
    uint32_t errs;
    uint32_t payload;
    _Alignas(8) uint8_t scratch[RX_CLUSTER_SIZE];
    uint8_t head[8];
    uint8_t data[RX_PAYLOAD];
} rx_arg_t;

static rx_arg_t g_rx_args[RX_THREADS];

static void rx_arg_fill(rx_arg_t *a, uint32_t cluster, uint32_t *out_used)
{
    uint32_t payload = a->payload;
    uint32_t used = 16u + ((cluster * 37u + 11u) % (payload - 8u - 32u));
    rx_pat(a->head, 8u, (uint8_t)(0x41u + (cluster & 0x3Fu)));
    rx_pat(a->data, used, (uint8_t)(0x91u + (cluster & 0x1Fu)));
    *out_used = used;
}

static RX_THREAD_RET rx_worker(void *arg)
{
    rx_arg_t *a = (rx_arg_t *)arg;
    uint32_t i;
    for (i = 0u; i < RX_ITERS; i++) {
        uint32_t cluster;
        uint32_t used = 0u;
        stfs_st_io_result_t r;
        stfs_status_t rc;
        if (a->phase == 0u) {
            cluster = RX_BASE_FRESH + a->tid * RX_ITERS + i;
        } else {
            cluster = RX_BASE_RMW + a->tid * RX_ITERS + i;
        }
        rx_arg_fill(a, cluster, &used);
        rx_io_init(&r);
        rc = stfs_st_cluster_write_headed_ex(a->fx->h, (stfs_cluster_t)cluster,
                                             a->scratch, (uint32_t)sizeof(a->scratch),
                                             a->head, 8u, a->data, used,
                                             (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                             (a->phase == 0u) ? STFS_ST_REENT_HEADED_FRESH
                                                               : STFS_ST_REENT_HEADED_EXISTING,
                                             &r);
        if (rc != STFS_OK || r.bytes_done != 8u + used || r.clusters_touched != 1u) {
            a->errs++;
        }
    }
    RX_THREAD_RETVAL;
}

static void test_rx_concurrency(void)
{
    rx_fx_t *fx = &g_rx;
    rx_thread_t th[RX_THREADS];
    uint32_t payload;
    uint32_t t, i;
    stfs_st_io_result_t r;
    stfs_st_stats_t st0;
    uint8_t unw0[sizeof(fx->ctx.unwritten)];
    uint32_t n0;
    uint64_t w0, r0;
    unsigned long long wc0, wf0, wr0, wb0, wbk0;
    unsigned long long devw0;
    uint32_t total_errs = 0u;
    uint8_t out[RX_PAYLOAD];
    uint8_t s[RX_CLUSTER_SIZE];

    rcheck(rx_init(fx), "conc: init");
    payload = (uint32_t)fx->ctx.payload_bytes;
    for (t = 0u; t < RX_THREADS; t++) {
        g_rx_args[t].fx = fx;
        g_rx_args[t].tid = t;
        g_rx_args[t].phase = 0u;
        g_rx_args[t].errs = 0u;
        g_rx_args[t].payload = payload;
    }

    /* ---- phase 1: 并发 FRESH（先把目标簇涂成 0xEE 脏数据，证明零底不读盘） ---- */
    for (i = 0u; i < RX_THREADS * RX_ITERS; i++) {
        memset(rx_raw(fx, RX_BASE_FRESH + i), 0xEE, RX_CLUSTER_SIZE);
    }
    memset(fx->scratch, 0x5A, sizeof(fx->scratch));
    memcpy(&st0, &fx->ctx.stats, sizeof(st0));
    memcpy(unw0, fx->ctx.unwritten, sizeof(unw0));
    n0 = fx->ctx.unwritten_n;
    w0 = fx->dev.write_calls;
    r0 = fx->dev.read_calls;
    devw0 = stfs_st_dbg_dev_wr_calls;
    wc0 = g_stfs_st_wcwin_buffered;
    wf0 = g_stfs_st_wcwin_flushed;
    wr0 = g_stfs_st_wcwin_runs;
    wb0 = g_stfs_st_wcwin_begin_calls;
    wbk0 = g_stfs_st_wcwin_begin_ok;
    for (t = 0u; t < RX_THREADS; t++) {
        rcheck(rx_thread_start(&th[t], rx_worker, &g_rx_args[t]) == 0, "conc: start thread");
    }
    for (t = 0u; t < RX_THREADS; t++) { rx_thread_join(th[t]); }
    for (t = 0u; t < RX_THREADS; t++) { total_errs += g_rx_args[t].errs; }
    rcheck(total_errs == 0u, "conc FRESH: zero per-call errors");
    rcheck(fx->dev.write_calls - w0 == (uint64_t)RX_THREADS * RX_ITERS,
           "conc FRESH: one device write per call");
    rcheck(fx->dev.read_calls == r0, "conc FRESH: zero device reads (no RMW)");
    rcheck(stfs_st_dbg_dev_wr_calls == devw0, "conc FRESH: global dev_wr_calls untouched");
    rcheck(memcmp(&st0, &fx->ctx.stats, sizeof(st0)) == 0, "conc FRESH: ctx->stats untouched");
    rcheck(fx->ctx.unwritten_n == n0 && memcmp(unw0, fx->ctx.unwritten, sizeof(unw0)) == 0,
           "conc FRESH: unwritten table untouched");
    rcheck(rx_all_byte(fx->scratch, (uint32_t)sizeof(fx->scratch), 0x5Au),
           "conc FRESH: shared scratch untouched");
    rcheck(g_stfs_st_wcwin_buffered == wc0 && g_stfs_st_wcwin_flushed == wf0 &&
           g_stfs_st_wcwin_runs == wr0 && g_stfs_st_wcwin_begin_calls == wb0 &&
           g_stfs_st_wcwin_begin_ok == wbk0, "conc FRESH: wcwin globals untouched");
    for (t = 0u; t < RX_THREADS; t++) {
        for (i = 0u; i < RX_ITERS; i++) {
            uint32_t cluster = RX_BASE_FRESH + t * RX_ITERS + i;
            uint32_t used = 0u;
            rx_arg_fill(&g_rx_args[t], cluster, &used);
            rx_io_init(&r);
            if (stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)cluster, s, sizeof(s),
                                        out, (uint32_t)sizeof(out),
                                        (uint32_t)STFS_VERIFY_CRC32C, &r) != STFS_OK ||
                memcmp(out, g_rx_args[t].head, 8u) != 0 ||
                memcmp(out + 8u, g_rx_args[t].data, used) != 0 ||
                !rx_all_byte(out + 8u + used, payload - 8u - used, 0u)) {
                rcheck(0, "conc FRESH: content mismatch");
            }
        }
    }
    rcheck(1, "conc FRESH: all clusters verified");

    /* ---- phase 2: 并发 EXISTING RMW（每线程各自簇；旧内容由旧路径整簇写实） ---- */
    for (t = 0u; t < RX_THREADS; t++) {
        for (i = 0u; i < RX_ITERS; i++) {
            uint32_t cluster = RX_BASE_RMW + t * RX_ITERS + i;
            uint8_t oldp[RX_PAYLOAD];
            rx_pat(oldp, payload, (uint8_t)(0x30u + (cluster & 0x1Fu)));
            rx_io_init(&r);
            if (stfs_st_cluster_write(fx->h, (stfs_cluster_t)cluster, oldp, payload,
                                      (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) != STFS_OK) {
                rcheck(0, "conc RMW: seed cluster failed");
            }
            g_rx_args[t].phase = 1u;
            g_rx_args[t].errs = 0u;
        }
    }
    memset(fx->scratch, 0x5A, sizeof(fx->scratch));
    memcpy(&st0, &fx->ctx.stats, sizeof(st0));
    memcpy(unw0, fx->ctx.unwritten, sizeof(unw0));
    n0 = fx->ctx.unwritten_n;
    w0 = fx->dev.write_calls;
    r0 = fx->dev.read_calls;
    devw0 = stfs_st_dbg_dev_wr_calls;
    wc0 = g_stfs_st_wcwin_buffered;
    wf0 = g_stfs_st_wcwin_flushed;
    wr0 = g_stfs_st_wcwin_runs;
    wb0 = g_stfs_st_wcwin_begin_calls;
    wbk0 = g_stfs_st_wcwin_begin_ok;
    for (t = 0u; t < RX_THREADS; t++) {
        rcheck(rx_thread_start(&th[t], rx_worker, &g_rx_args[t]) == 0, "conc RMW: start thread");
    }
    for (t = 0u; t < RX_THREADS; t++) { rx_thread_join(th[t]); }
    total_errs = 0u;
    for (t = 0u; t < RX_THREADS; t++) { total_errs += g_rx_args[t].errs; }
    rcheck(total_errs == 0u, "conc RMW: zero per-call errors");
    rcheck(fx->dev.write_calls - w0 == (uint64_t)RX_THREADS * RX_ITERS,
           "conc RMW: one device write per call");
    rcheck(fx->dev.read_calls - r0 == (uint64_t)RX_THREADS * RX_ITERS,
           "conc RMW: one device read per call");
    rcheck(stfs_st_dbg_dev_wr_calls == devw0, "conc RMW: global dev_wr_calls untouched");
    rcheck(memcmp(&st0, &fx->ctx.stats, sizeof(st0)) == 0, "conc RMW: ctx->stats untouched");
    rcheck(fx->ctx.unwritten_n == n0 && memcmp(unw0, fx->ctx.unwritten, sizeof(unw0)) == 0,
           "conc RMW: unwritten table untouched");
    rcheck(rx_all_byte(fx->scratch, (uint32_t)sizeof(fx->scratch), 0x5Au),
           "conc RMW: shared scratch untouched");
    rcheck(g_stfs_st_wcwin_buffered == wc0 && g_stfs_st_wcwin_flushed == wf0 &&
           g_stfs_st_wcwin_runs == wr0 && g_stfs_st_wcwin_begin_calls == wb0 &&
           g_stfs_st_wcwin_begin_ok == wbk0, "conc RMW: wcwin globals untouched");
    for (t = 0u; t < RX_THREADS; t++) {
        for (i = 0u; i < RX_ITERS; i++) {
            uint32_t cluster = RX_BASE_RMW + t * RX_ITERS + i;
            uint32_t used = 0u;
            uint8_t oldp[RX_PAYLOAD];
            rx_arg_fill(&g_rx_args[t], cluster, &used);
            rx_pat(oldp, payload, (uint8_t)(0x30u + (cluster & 0x1Fu)));
            memcpy(oldp, g_rx_args[t].head, 8u);
            memcpy(oldp + 8u, g_rx_args[t].data, used);
            rx_io_init(&r);
            if (stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)cluster, s, sizeof(s),
                                        out, (uint32_t)sizeof(out),
                                        (uint32_t)STFS_VERIFY_CRC32C, &r) != STFS_OK ||
                memcmp(out, oldp, payload) != 0) {
                rcheck(0, "conc RMW: merged content mismatch");
            }
        }
    }
    rcheck(1, "conc RMW: all merged clusters verified");

    rx_close(fx);
    rx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* ⑥ 入口边界：尺寸门、无效参数、只读卷、读校验模式                   */
/* ------------------------------------------------------------------ */

static void test_rx_bounds(void)
{
    rx_fx_t *fx = &g_rx;
    stfs_st_io_result_t r;
    uint8_t head[8];
    uint8_t data[32];
    uint8_t out[RX_PAYLOAD];
    uint8_t s[RX_CLUSTER_SIZE];
    uint32_t payload;
    uint64_t w0;

    rcheck(rx_init(fx), "bounds: init");
    payload = (uint32_t)fx->ctx.payload_bytes;
    rx_pat(head, 8u, 0x11u);
    rx_pat(data, 32u, 0x22u);
    w0 = fx->dev.write_calls;

    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(STFS_HANDLE_INVALID, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_INVALID_HANDLE,
           "bounds: bad handle => INVALID_HANDLE");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, NULL) == STFS_ERR_INVALID_ARG,
           "bounds: out NULL => INVALID_ARG");
    rx_io_init(&r);
    r.struct_size = 4u;
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) ==
           STFS_ERR_STRUCT_SIZE_INVALID, "bounds: small out->struct_size");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           0u, &r) == STFS_ERR_INVALID_ARG,
           "bounds: mode 0 => INVALID_ARG");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           3u, &r) == STFS_ERR_INVALID_ARG,
           "bounds: mode 3 => INVALID_ARG");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, NULL, sizeof(s),
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_INVALID_ARG,
           "bounds: scratch NULL => INVALID_ARG");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s) - 1u,
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_BUFFER_TOO_SMALL,
           "bounds: short scratch => BUFFER_TOO_SMALL");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, NULL, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_INVALID_ARG,
           "bounds: data NULL => INVALID_ARG");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           NULL, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_INVALID_ARG,
           "bounds: head NULL with head_len != 0 => INVALID_ARG");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, data, payload - 8u + 1u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_BUFFER_TOO_SMALL,
           "bounds: head+data > payload => BUFFER_TOO_SMALL");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, data, 32u, 99u,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_INVALID_ARG,
           "bounds: bad purpose => INVALID_ARG");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, fx->ctx.cluster_count, s, sizeof(s),
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_INVALID_ARG,
           "bounds: cluster out of range => INVALID_ARG");
    rcheck(fx->dev.write_calls == w0, "bounds: rejected calls performed zero device writes");

    /* out->struct_size = 0（兼容路径）允许 */
    memset(&r, 0, sizeof(r));
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_OK,
           "bounds: struct_size=0 accepted");
    rcheck(r.struct_size == (uint32_t)sizeof(r), "bounds: out struct_size filled");

    /* 读入口边界 */
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_CRC32C_AND_REPAIR, &r) == STFS_ERR_INVALID_ARG,
           "read: AND_REPAIR rejected");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)50u, NULL, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_NONE, &r) == STFS_ERR_INVALID_ARG,
           "read: scratch NULL rejected");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s) - 1u,
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_NONE, &r) == STFS_ERR_BUFFER_TOO_SMALL,
           "read: short scratch rejected");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                   NULL, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_NONE, &r) == STFS_ERR_BUFFER_TOO_SMALL,
           "read: buf NULL rejected");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                   out, payload - 1u,
                                   (uint32_t)STFS_VERIFY_NONE, &r) == STFS_ERR_BUFFER_TOO_SMALL,
           "read: short buf rejected");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, fx->ctx.cluster_count, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_NONE, &r) == STFS_ERR_INVALID_ARG,
           "read: cluster out of range rejected");
    memset(rx_raw(fx, 51u), 0xEE, RX_CLUSTER_SIZE);
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)51u, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_ERR_CORRUPT,
           "read: CRC mismatch => CORRUPT");
    rcheck(r.bad_cluster == 51u && r.bad_lba == rx_cluster_lba(fx, 51u) &&
           r.crc_expected != r.crc_actual, "read: CORRUPT fields filled");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)51u, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_NONE, &r) == STFS_OK,
           "read: verify=NONE skips CRC check");
    rcheck(rx_all_byte(out, payload, 0xEEu), "read: NONE returns raw payload");

    /* 只读卷：写拒、读通 */
    rx_close(fx);
    rcheck(rx_open_ctx(fx, STFS_ST_OPEN_READ_ONLY), "bounds: reopen read-only");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_write_headed_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                           head, 8u, data, 32u,
                                           (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                           STFS_ST_REENT_HEADED_FRESH, &r) == STFS_ERR_READ_ONLY,
           "bounds: read-only write => READ_ONLY");
    rx_io_init(&r);
    rcheck(stfs_st_cluster_read_ex(fx->h, (stfs_cluster_t)50u, s, sizeof(s),
                                   out, (uint32_t)sizeof(out),
                                   (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK,
           "bounds: read-only read OK");

    rx_close(fx);
    rx_dispose(fx);
}

int stfs_test_reentrant_run(int *out_checks)
{
    g_rx_checks = 0;
    g_rx_fails = 0;
    test_rx_fresh_matches_old();
    test_rx_existing_rmw_matches_old();
    test_rx_isolation();
    test_rx_failure_and_reclaim();
    test_rx_concurrency();
    test_rx_bounds();
    if (out_checks != NULL) { *out_checks = g_rx_checks; }
    return g_rx_fails;
}
