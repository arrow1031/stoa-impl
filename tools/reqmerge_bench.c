/*
 * reqmerge_bench.c — 判据②「顺序请求合并到 ≥64 KiB」的**离线测量夹具**（不是产品代码）
 * ============================================================================
 * 归属：tools/（宿主工具；允许 heap/printf；只经 30 的**公开面**调用）。
 *
 * 为什么要有它：判据②的读数是"1 MB 顺序读/写各有几次**设备往返**、每次多大"。
 * 直到现在这个数只能靠 stfs_use 的 io-count（30 层计数器）间接看，
 * 且镜像在宿主文件系统上——缓存/预读会污染"往返"的口径。
 * 本夹具把介质换成**RAM 注入设备**（与 30/test/test_device.c 同一形状：
 * 纯内存镜像 + 调用计数），于是：
 *   · 一次设备读/写 = 一次 memcpy + 一次计数，没有 OS 缓存、没有预读；
 *   · 每次请求的字节数直接进直方图（不靠平均值反推）。
 *
 * 覆盖三种口径（都只调 30 的公开入口）：
 *   R1  stfs_st_read 一次要 1 MiB                —— "顺序读一个请求"
 *   R2  按块逐次读（每块一次载荷读）              —— 40 的交付粒度
 *   R3  40 旧路径模拟（每块 16 B 块头 + 载荷读）  —— 515 次/MB 的来源
 *   W1  stfs_st_write 一次写 1 MiB               —— "顺序写一个请求"
 *
 * 用法：
 *   reqmerge_bench [--merge 0|1] [--bytes N] [--cluster K]
 *
 * 判定口径：**设备往返次数** = 设备回调被调用的次数（bytes 由直方图给出）。
 * SPDX-License-Identifier: Apache-2.0
 */

/* 非 Windows 主机走 `clock_gettime(CLOCK_MONOTONIC)`：严格 `-std=c11` 下它由 POSIX 特性宏
 * 门控 ⇒ 必须在**任何系统头之前**声明，否则 Linux 构建报隐式声明。Windows 分支不用它。 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 墙钟计时（吞吐口径）：RAM 注入设备上的写/读是 memcpy 级，毫秒级计时不够分辨 ⇒ 用 µs。 */
#ifdef _WIN32
#include <windows.h>
static double bn_now_us(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) { (void)QueryPerformanceFrequency(&freq); }
    (void)QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000000.0 / (double)freq.QuadPart;
}
#else
#include <time.h>
static double bn_now_us(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000000.0 + (double)ts.tv_nsec / 1000.0;
}
#endif

#define BN_SECTOR      512u
#define BN_CLUSTER     4096u
#define BN_VOLUME_MIB  128u
#define BN_SECTORS     ((uint64_t)BN_VOLUME_MIB * 1024ull * 1024ull / BN_SECTOR)
#define BN_SCRATCH_AUTO 0xFFFFFFFFu  /* 未给 --scratch ⇒ 按 30 的宏给足（1 簇 + 合并窗口） */
#define BN_HIST_BUCKETS 6u

/* ---------------------------------------------------------------- SHA-256 */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; uint32_t used; } sha256_t;

static const uint32_t BN_K[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u };

static uint32_t bn_ror(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

static void bn_sha_block(sha256_t *s, const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h, t1, t2; int i;
    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = bn_ror(w[i-15],7) ^ bn_ror(w[i-15],18) ^ (w[i-15] >> 3);
        uint32_t s1 = bn_ror(w[i-2],17) ^ bn_ror(w[i-2],19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a=s->h[0]; b=s->h[1]; c=s->h[2]; d=s->h[3]; e=s->h[4]; f=s->h[5]; g=s->h[6]; h=s->h[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = bn_ror(e,6) ^ bn_ror(e,11) ^ bn_ror(e,25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t S0 = bn_ror(a,2) ^ bn_ror(a,13) ^ bn_ror(a,22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        t1 = h + S1 + ch + BN_K[i] + w[i];
        t2 = S0 + mj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    s->h[0]+=a; s->h[1]+=b; s->h[2]+=c; s->h[3]+=d;
    s->h[4]+=e; s->h[5]+=f; s->h[6]+=g; s->h[7]+=h;
}

static void bn_sha_init(sha256_t *s)
{
    s->h[0]=0x6a09e667u; s->h[1]=0xbb67ae85u; s->h[2]=0x3c6ef372u; s->h[3]=0xa54ff53au;
    s->h[4]=0x510e527fu; s->h[5]=0x9b05688cu; s->h[6]=0x1f83d9abu; s->h[7]=0x5be0cd19u;
    s->len = 0u; s->used = 0u;
}

static void bn_sha_update(sha256_t *s, const uint8_t *p, size_t n)
{
    s->len += (uint64_t)n;
    while (n > 0u) {
        size_t take = 64u - s->used;
        if (take > n) { take = n; }
        memcpy(s->buf + s->used, p, take);
        s->used += (uint32_t)take; p += take; n -= take;
        if (s->used == 64u) { bn_sha_block(s, s->buf); s->used = 0u; }
    }
}

static void bn_sha_final(sha256_t *s, char out[65])
{
    uint64_t bits = s->len * 8ull;
    uint8_t pad = 0x80u;
    static const char *hex = "0123456789abcdef";
    int i;
    bn_sha_update(s, &pad, 1u);
    while (s->used != 56u) { uint8_t z = 0u; bn_sha_update(s, &z, 1u); }
    {
        uint8_t b[8];
        for (i = 0; i < 8; i++) { b[i] = (uint8_t)(bits >> (56 - 8 * i)); }
        bn_sha_update(s, b, 8u);
    }
    for (i = 0; i < 8; i++) {
        out[i*8+0] = hex[(s->h[i] >> 28) & 0xFu];
        out[i*8+1] = hex[(s->h[i] >> 24) & 0xFu];
        out[i*8+2] = hex[(s->h[i] >> 20) & 0xFu];
        out[i*8+3] = hex[(s->h[i] >> 16) & 0xFu];
        out[i*8+4] = hex[(s->h[i] >> 12) & 0xFu];
        out[i*8+5] = hex[(s->h[i] >> 8) & 0xFu];
        out[i*8+6] = hex[(s->h[i] >> 4) & 0xFu];
        out[i*8+7] = hex[s->h[i] & 0xFu];
    }
    out[64] = 0;
}

/* ------------------------------------------------------- RAM 注入设备 */
typedef struct bn_dev {
    uint8_t *image;
    uint64_t sectors;
    uint64_t rd_calls, rd_bytes, wr_calls, wr_bytes;
    uint64_t hist_n[BN_HIST_BUCKETS], hist_b[BN_HIST_BUCKETS];
    uint64_t max_call_bytes;
} bn_dev_t;

static void bn_hist(bn_dev_t *d, uint32_t bytes)
{
    unsigned k;
    if (bytes <= 1024u) { k = 0u; }
    else if (bytes <= 4096u) { k = 1u; }
    else if (bytes <= 16384u) { k = 2u; }
    else if (bytes <= 65536u) { k = 3u; }
    else if (bytes <= 262144u) { k = 4u; }
    else { k = 5u; }
    d->hist_n[k]++; d->hist_b[k] += (uint64_t)bytes;
    if ((uint64_t)bytes > d->max_call_bytes) { d->max_call_bytes = (uint64_t)bytes; }
}

static stfs_status_t bn_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                             uint8_t *buf, uint32_t timeout_ms, uint32_t *sectors_done,
                             uint32_t *timed_out)
{
    bn_dev_t *d = (bn_dev_t *)dev->cookie;
    (void)timeout_ms;
    if (sectors_done != NULL) { *sectors_done = 0u; }
    if (timed_out != NULL) { *timed_out = 0u; }
    if (lba >= d->sectors || (uint64_t)count > d->sectors - lba) { return STFS_ERR_INVALID_ARG; }
    d->rd_calls++; d->rd_bytes += (uint64_t)count * BN_SECTOR;
    bn_hist(d, count * BN_SECTOR);
    memcpy(buf, d->image + lba * BN_SECTOR, (size_t)count * BN_SECTOR);
    if (sectors_done != NULL) { *sectors_done = count; }
    return STFS_OK;
}

static stfs_status_t bn_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                              const uint8_t *buf, uint32_t timeout_ms,
                              uint32_t *sectors_done, uint32_t *timed_out)
{
    bn_dev_t *d = (bn_dev_t *)dev->cookie;
    (void)timeout_ms;
    if (sectors_done != NULL) { *sectors_done = 0u; }
    if (timed_out != NULL) { *timed_out = 0u; }
    if (lba >= d->sectors || (uint64_t)count > d->sectors - lba) { return STFS_ERR_INVALID_ARG; }
    d->wr_calls++; d->wr_bytes += (uint64_t)count * BN_SECTOR;
    bn_hist(d, count * BN_SECTOR);
    memcpy(d->image + lba * BN_SECTOR, buf, (size_t)count * BN_SECTOR);
    if (sectors_done != NULL) { *sectors_done = count; }
    return STFS_OK;
}

static stfs_status_t bn_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    bn_dev_t *d = (bn_dev_t *)dev->cookie;
    *out_sectors = d->sectors;
    return STFS_OK;
}

static void bn_dev_init(bn_dev_t *d, stfs_sp_device_t *dev, uint64_t sectors)
{
    memset(d, 0, sizeof(*d));
    d->sectors = sectors;
    d->image = (uint8_t *)calloc((size_t)sectors * BN_SECTOR, 1u);
    memset(dev, 0, sizeof(*dev));
    dev->struct_size = (uint32_t)sizeof(*dev);
    dev->magic = STFS_SP_DEVICE_MAGIC;
    dev->cookie = d;
    dev->read_sectors = bn_read;
    dev->write_sectors = bn_write;
    dev->capacity_sectors = bn_capacity;
}

static void bn_dev_reset_counters(bn_dev_t *d)
{
    d->rd_calls = d->rd_bytes = d->wr_calls = d->wr_bytes = 0u;
    d->max_call_bytes = 0u;
    memset(d->hist_n, 0, sizeof(d->hist_n));
    memset(d->hist_b, 0, sizeof(d->hist_b));
}

/* ------------------------------------------------------------- 夹具 */
typedef struct bn_ctx {
    bn_dev_t dev;
    stfs_sp_device_t sdev;
    stfs_st_context_t ctx;
    stfs_handle_t h;
    uint8_t *scratch;
    uint32_t scratch_bytes;
    uint8_t *buf;
} bn_ctx_t;

static int bn_open(bn_ctx_t *c, uint32_t cluster, uint32_t scratch_bytes)
{
    stfs_status_t rc;

    memset(c, 0, sizeof(*c));
    bn_dev_init(&c->dev, &c->sdev, BN_SECTORS);
    if (c->dev.image == NULL) { return 0; }
    c->scratch = (uint8_t *)calloc(1u, scratch_bytes);
    c->buf = (uint8_t *)calloc(1u, BN_SECTORS * BN_SECTOR);
    if (c->scratch == NULL || c->buf == NULL) { return 0; }
    c->scratch_bytes = scratch_bytes;
    memset(&c->ctx, 0, sizeof(c->ctx));
    c->ctx.struct_size = (uint32_t)sizeof(c->ctx);
    c->ctx.flags = STFS_ST_OPEN_NO_BITMAP;    /* 只测读写粒度：位图不参与 */
    c->ctx.safe.struct_size = (uint32_t)sizeof(c->ctx.safe);
    c->ctx.safe.cluster_size = cluster;
    c->ctx.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    c->ctx.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    c->ctx.safe.device = (stfs_handle_t)(uintptr_t)&c->sdev;
    c->ctx.geometry.struct_size = (uint32_t)sizeof(c->ctx.geometry);
    c->ctx.geometry.cluster_size = cluster;
    c->ctx.cluster_scratch = c->scratch;
    c->ctx.cluster_scratch_bytes = scratch_bytes;
    rc = stfs_st_open(&c->ctx, &c->h);
    if (rc != STFS_OK) {
        printf("bench: open 失败 rc=%d\n", (int)rc);
        return 0;
    }
    return 1;
}

static void bn_close(bn_ctx_t *c)
{
    if (c->h != STFS_HANDLE_INVALID) { (void)stfs_st_close(c->h); }
    free(c->buf); free(c->scratch); free(c->dev.image);
}

/* 确定性模式：seed + 序号运算，避免依赖 rand() */
static void bn_pattern(uint8_t *p, size_t n, uint32_t seed)
{
    size_t i;
    for (i = 0; i < n; i++) { p[i] = (uint8_t)(seed + (uint32_t)i * 31u + (uint32_t)(i >> 7)); }
}

static void bn_print(const char *tag, bn_dev_t *d, const char *sha, double us)
{
    static const char *names[BN_HIST_BUCKETS] = {"<=1K","<=4K","<=16K","<=64K","<=256K",">256K"};
    uint64_t bytes = (tag[0] == 'r') ? d->rd_bytes : d->wr_bytes;
    double mibps = (us > 0.0) ? ((double)bytes / 1048576.0) / (us / 1000000.0) : 0.0;
    unsigned i;
    printf("%s calls=%llu bytes=%llu max=%llu sha=%s us=%.0f mibps=%.1f hist=", tag,
           (unsigned long long)(tag[0] == 'r' ? d->rd_calls : d->wr_calls),
           (unsigned long long)(tag[0] == 'r' ? d->rd_bytes : d->wr_bytes),
           (unsigned long long)d->max_call_bytes, sha, us, mibps);
    for (i = 0; i < BN_HIST_BUCKETS; i++) {
        printf("%s%s:%llu/%llu", (i == 0u) ? "" : ",", names[i],
               (unsigned long long)d->hist_n[i], (unsigned long long)d->hist_b[i]);
    }
    printf("\n");
}

/* R1：一次 stfs_st_read 读 1 MiB */
static int scen_read_one(bn_ctx_t *c, uint32_t bytes)
{
    stfs_st_io_options_t io;
    stfs_st_io_result_t res;
    sha256_t s;
    char sha[65];
    stfs_status_t rc;
    double t0, t1;

    bn_dev_reset_counters(&c->dev);
    memset(&io, 0, sizeof(io));
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    io.struct_size = (uint32_t)sizeof(io);
    io.offset = 0u;
    io.length = bytes;
    io.buf = c->buf;
    io.buf_len = bytes;
    io.verify = (uint32_t)STFS_VERIFY_CRC32C;
    t0 = bn_now_us();
    rc = stfs_st_read(c->h, &io, &res);
    t1 = bn_now_us();
    if (rc != STFS_OK) { printf("bench: read rc=%d\n", (int)rc); return 1; }
    bn_sha_init(&s);
    bn_sha_update(&s, c->buf, bytes);
    bn_sha_final(&s, sha);
    bn_print("read1", &c->dev, sha, t1 - t0);
    return 0;
}

/* R2/R3：按块读（R2 只读载荷；R3 每块先读 16 B 块头，即 40 旧路径） */
static int scen_read_blocks(bn_ctx_t *c, uint32_t bytes, uint32_t hdr_len)
{
    stfs_st_io_options_t io;
    stfs_st_io_result_t res;
    sha256_t s;
    char sha[65];
    uint8_t hdr[16];
    uint32_t payload = c->ctx.payload_bytes;
    uint32_t off = 0u;
    uint8_t *out = (uint8_t *)calloc(1u, bytes);
    double t0, t1;

    if (out == NULL) { return 1; }
    bn_dev_reset_counters(&c->dev);
    t0 = bn_now_us();
    while (off < bytes) {
        uint32_t chunk = payload;
        if (chunk > bytes - off) { chunk = bytes - off; }
        if (hdr_len != 0u) {
            memset(&io, 0, sizeof(io));
            memset(&res, 0, sizeof(res));
            res.struct_size = (uint32_t)sizeof(res);
            io.struct_size = (uint32_t)sizeof(io);
            io.offset = off; io.length = hdr_len; io.buf = hdr; io.buf_len = hdr_len;
            io.verify = (uint32_t)STFS_VERIFY_CRC32C;
            if (stfs_st_read(c->h, &io, &res) != STFS_OK) { free(out); return 1; }
            if (chunk > hdr_len) { chunk -= hdr_len; } else { hdr_len = 0u; }
        }
        memset(&io, 0, sizeof(io));
        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        io.struct_size = (uint32_t)sizeof(io);
        io.offset = off + hdr_len; io.length = chunk;
        io.buf = out + off; io.buf_len = chunk;
        io.verify = (uint32_t)STFS_VERIFY_CRC32C;
        if (stfs_st_read(c->h, &io, &res) != STFS_OK) { free(out); return 1; }
        off += payload;
    }
    t1 = bn_now_us();
    bn_sha_init(&s);
    bn_sha_update(&s, out, bytes);
    bn_sha_final(&s, sha);
    bn_print((hdr_len != 0u) ? "read40" : "readblk", &c->dev, sha, t1 - t0);
    free(out);
    return 0;
}

/* W1：一次 stfs_st_write 写 1 MiB（随后全量读回并比对 sha） */
static int scen_write_one(bn_ctx_t *c, uint32_t bytes)
{
    stfs_st_io_options_t io;
    stfs_st_io_result_t res;
    sha256_t s;
    char sha_w[65], sha_r[65];
    uint8_t *src = (uint8_t *)calloc(1u, bytes);
    int bad = 0;
    double t0, t1, tr0, tr1;

    if (src == NULL) { return 1; }
    bn_pattern(src, bytes, 7u);
    bn_sha_init(&s); bn_sha_update(&s, src, bytes); bn_sha_final(&s, sha_w);
    bn_dev_reset_counters(&c->dev);
    memset(&io, 0, sizeof(io));
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    io.struct_size = (uint32_t)sizeof(io);
    io.offset = 0u; io.length = bytes; io.buf = src; io.buf_len = bytes;
    io.purpose = (uint32_t)STFS_ST_PURPOSE_NORMAL;
    t0 = bn_now_us();
    if (stfs_st_write(c->h, &io, &res) != STFS_OK) {
        printf("bench: write rc=%d\n", (int)res.bytes_done); free(src); return 1;
    }
    t1 = bn_now_us();
    bn_print("write1", &c->dev, sha_w, t1 - t0);
    /* 读回：数据正确性（逐字节 + sha） */
    bn_dev_reset_counters(&c->dev);
    memset(&io, 0, sizeof(io));
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    io.struct_size = (uint32_t)sizeof(io);
    io.offset = 0u; io.length = bytes; io.buf = c->buf; io.buf_len = bytes;
    io.verify = (uint32_t)STFS_VERIFY_CRC32C;
    tr0 = bn_now_us();
    if (stfs_st_read(c->h, &io, &res) != STFS_OK) { free(src); return 1; }
    tr1 = bn_now_us();
    bn_sha_init(&s); bn_sha_update(&s, c->buf, bytes); bn_sha_final(&s, sha_r);
    bad = (memcmp(src, c->buf, bytes) != 0);
    printf("write-verify: sha_w=%s sha_r=%s equal=%s read_us=%.0f\n",
           sha_w, sha_r, bad ? "NO" : "YES", tr1 - tr0);
    free(src);
    return bad;
}

static uint32_t arg_u32(const char *s, uint32_t dflt)
{
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    return (end != NULL && *end == 0 && v <= 0xFFFFFFFFul) ? (uint32_t)v : dflt;
}

static void usage(void)
{
    printf("reqmerge_bench [--merge 0|1] [--bytes N] [--cluster K] [--scratch N]\n");
    printf("  --merge   0=逐簇旧路径（默认） 1=顺序请求合并\n");
    printf("  --bytes   每个场景搬多少字节（默认 1 MiB）\n");
    printf("  --scratch 簇工作区字节数（默认按 30 的宏给足；0 = 关回 1 簇 ⇒ 写合并自动退回逐簇）\n");
}

int main(int argc, char **argv)
{
    bn_ctx_t c;
    uint32_t bytes = 1024u * 1024u;
    uint32_t cluster = BN_CLUSTER;
    uint32_t scratch = BN_SCRATCH_AUTO;
    int merge = 0;
    int i, bad = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--merge") == 0 && i + 1 < argc) { merge = (int)arg_u32(argv[++i], 0u); }
        else if (strcmp(argv[i], "--bytes") == 0 && i + 1 < argc) { bytes = arg_u32(argv[++i], bytes); }
        else if (strcmp(argv[i], "--cluster") == 0 && i + 1 < argc) { cluster = arg_u32(argv[++i], cluster); }
        else if (strcmp(argv[i], "--scratch") == 0 && i + 1 < argc) { scratch = arg_u32(argv[++i], scratch); }
        else { usage(); return 2; }
    }
    if ((bytes % (cluster - STFS_STORAGE_CLUSTER_HEAD_BYTES)) != 0u) {
        /* 只要求能整除块载荷；不足一块的尾巴由实现走旧路径 */
    }
    /* 预算档位：未给 ⇒ 30 的宏（1 簇 + 合并窗口）；0 ⇒ 1 簇（改前行为）；小于 1 簇按 1 簇。 */
    if (scratch == BN_SCRATCH_AUTO) {
        scratch = STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(cluster);
    } else if (scratch < cluster) {
        scratch = cluster;
    }
    stfs_st_reqmerge_set(merge);
    printf("bench: merge=%d bytes=%u cluster=%u scratch=%u staging=%u payload=%u\n",
           merge, bytes, cluster, scratch,
           (scratch > cluster) ? (scratch - cluster) : 0u,
           cluster - (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES);
    if (!bn_open(&c, cluster, scratch)) { return 1; }

    bad |= scen_write_one(&c, bytes);
    bad |= scen_read_one(&c, bytes);
    bad |= scen_read_blocks(&c, bytes, 0u);
    bad |= scen_read_blocks(&c, bytes, 16u);

    bn_close(&c);
    printf("bench_result: %s\n", bad ? "PROBLEM" : "OK");
    return bad;
}
