/*
 * test_chunk_read.c — v4 解压读路径独立测试（含变异自证）
 * ============================================================================
 * 判据（task-163 本卡）：
 *   test_cr_roundtrip      压缩入 → 解压出**逐字节相同**：随机 / 全零 / 高压缩比 / 混合，
 *                          各覆盖 3 / 4 / 5 / 16 个 chunk（K=4 页/chunk）+ 末页部分页
 *   test_cr_chunk_counts   K=4 布局：页→chunk 映射、跨 block 边界读（3/4/5/16 块）
 *   test_cr_reject_corrupt 索引缺失/魔数/CRC/链断/未知 K/未知 codec/非法解压流 ⇒ 分类拒绝，
 *                          且失败时**绝不**把原始/存储字节写进目标缓冲
 *   test_cr_read_amp       页对齐 4 KiB 读设备簇数 ≤2（P4 几何判据，读侧复算）
 *   test_cr_raw_pages      不可压缩页走 raw 拷贝路径（含 raw/压缩混排）
 * 失败输出 `FAIL <test_name>: ...`，退出码 1。
 *
 * 注意：本文件里的 fx_build() 只是**测试夹具构造器**，不是压缩写路径；
 * 它按提案字节布局铺一张 CKI4 表 + 数据区，用来喂读路径。产品代码里没有写侧。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_read_internal.h"

#include "lz4_block_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FX_MAX_PAGES   128u
#define FX_MAX_CHUNKS  32u
#define FX_MAX_FILE    (16u * 16384u + 4096u)
#define FX_TABLE_BYTES 16384u
#define FX_DATA_BYTES  (FX_MAX_FILE + 8192u)

/* 夹具：一张 chunk table + 一段数据区（紧排，raw 4096 页按写侧 invariant 补 ≤7 B padding）。 */
typedef struct {
    uint8_t table[FX_TABLE_BYTES];
    uint32_t table_len;
    uint8_t data[FX_DATA_BYTES];
    uint32_t data_len;
    uint32_t file_size;
    uint32_t pages;
    uint32_t chunks;
    uint32_t k;
    uint32_t raw_pages;
    uint32_t comp_pages;
    uint32_t padded_pages;
} fixture_t;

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

static void checkf(int cond, const char *fmt, unsigned a, unsigned b)
{
    char msg[192];

    if (cond) {
        g_checks++;
        return;
    }
    snprintf(msg, sizeof(msg), fmt, a, b);
    check(0, msg);
}

/* ---------------- 夹具构造（测试专用，不是产品写路径） ---------------- */

static uint32_t fx_crc32c(uint32_t crc, const uint8_t *p, uint32_t n)
{
    uint32_t i;
    uint32_t b;

    for (i = 0u; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (b = 0u; b < 8u; b++) {
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
        }
    }
    return crc;
}

static void fx_wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void fx_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void fx_wr64(uint8_t *p, uint64_t v)
{
    fx_wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    fx_wr32(p + 4u, (uint32_t)(v >> 32));
}

static uint32_t fx_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* CRC 口径：覆盖 [0..28) + descriptors + 全部 index blob（连续尾部）。 */
static void crc_fix_buf(uint8_t *buf, uint32_t len, uint32_t chunk_count)
{
    uint32_t body = STFS_CR_TABLE_HEADER_BYTES + chunk_count * STFS_CR_DESC_BYTES;
    uint32_t crc = 0xFFFFFFFFu;

    crc = fx_crc32c(crc, buf, 28u);
    crc = fx_crc32c(crc, buf + STFS_CR_TABLE_HEADER_BYTES,
                    body - STFS_CR_TABLE_HEADER_BYTES);
    crc = fx_crc32c(crc, buf + body, len - body);
    fx_wr32(buf + 28u, crc ^ 0xFFFFFFFFu);
}

static uint32_t fx_page_logical(uint32_t file_size, uint32_t page)
{
    uint32_t start = page * STFS_CR_PAGE_BYTES;
    uint32_t left = file_size - start;
    return (left >= STFS_CR_PAGE_BYTES) ? STFS_CR_PAGE_BYTES : left;
}

static uint32_t g_lz4_ws[STFS_LZ4_WORKSPACE_BYTES / 4u];  /* 16 KiB，4 字节对齐 */

static int fx_build(fixture_t *fx, const uint8_t *src, uint32_t file_size, uint32_t k,
                    uint64_t data_first_cluster)
{
    uint8_t tmp[STFS_CR_PAGE_BYTES + 64u];
    uint32_t page = 0u;
    uint32_t ci;
    uint32_t cur = 0u;
    uint32_t body;
    uint32_t idx;
    uint32_t data_clusters;

    memset(fx, 0, sizeof(*fx));
    fx->file_size = file_size;
    fx->k = k;
    fx->pages = (file_size + STFS_CR_PAGE_BYTES - 1u) / STFS_CR_PAGE_BYTES;
    fx->chunks = (fx->pages + k - 1u) / k;
    if (fx->pages > FX_MAX_PAGES || fx->chunks > FX_MAX_CHUNKS) {
        return -1;
    }
    body = STFS_CR_TABLE_HEADER_BYTES + fx->chunks * STFS_CR_DESC_BYTES;
    idx = body;
    for (ci = 0u; ci < fx->chunks; ci++) {
        uint32_t chunk_pages = (ci + 1u < fx->chunks) ? k : (fx->pages - ci * k);
        uint32_t chunk_base = cur;
        stfs_ci_page_t entries[STFS_CI_MAX_PAGES];
        uint8_t blob[STFS_CI_HEADER_BYTES + STFS_CI_MAX_PAGES * STFS_CI_ENTRY_BYTES];
        uint32_t blob_len = 0u;
        uint32_t pi;
        uint8_t *desc = fx->table + STFS_CR_TABLE_HEADER_BYTES + ci * STFS_CR_DESC_BYTES;

        for (pi = 0u; pi < chunk_pages; pi++) {
            uint32_t plen = fx_page_logical(file_size, page);
            const uint8_t *p = src + (uint64_t)page * STFS_CR_PAGE_BYTES;
            uint32_t clen = 0u;
            int32_t rc = stfs_lz4_compress(p, plen, tmp, sizeof(tmp), g_lz4_ws,
                                          sizeof(g_lz4_ws), &clen);
            if (rc != STFS_LZ4_OK) {
                return -2;
            }
            if (clen >= plen || clen > STFS_CR_COMPRESSED_PAGE_MAX) {
                /* raw 页：整页 4096 且起点 > 4080（= 2*4088-4096）时补 ≤7 B 到下一簇边界。 */
                if (plen == STFS_CR_PAGE_BYTES && (cur % STFS_CR_CLUSTER_PAYLOAD) > 4080u) {
                    uint32_t pad = STFS_CR_CLUSTER_PAYLOAD - (cur % STFS_CR_CLUSTER_PAYLOAD);
                    cur += pad;
                    fx->padded_pages++;
                }
                entries[pi].off = cur - chunk_base;
                entries[pi].length = plen;
                entries[pi].raw = 1u;
                memcpy(fx->data + cur, p, plen);
                cur += plen;
                fx->raw_pages++;
            } else {
                entries[pi].off = cur - chunk_base;
                entries[pi].length = clen;
                entries[pi].raw = 0u;
                memcpy(fx->data + cur, tmp, clen);
                cur += clen;
                fx->comp_pages++;
            }
            page++;
        }
        if (stfs_ci_encode(entries, chunk_pages, blob, sizeof(blob), &blob_len) != STFS_CI_OK) {
            return -3;
        }
        if (idx + blob_len > FX_TABLE_BYTES) {
            return -4;
        }
        memcpy(fx->table + idx, blob, blob_len);
        fx_wr64(desc, (uint64_t)chunk_base);
        fx_wr32(desc + 8u, cur - chunk_base);
        fx_wr32(desc + 12u, idx);
        fx_wr32(desc + 16u, blob_len);
        fx_wr32(desc + 20u, 0u);
        idx += blob_len;
    }
    fx->data_len = cur;
    fx->table_len = idx;
    data_clusters = (cur + STFS_CR_CLUSTER_PAYLOAD - 1u) / STFS_CR_CLUSTER_PAYLOAD;
    fx->table[0] = 'C';
    fx->table[1] = 'K';
    fx->table[2] = 'I';
    fx->table[3] = '4';
    fx->table[4] = 1u;
    fx->table[5] = 12u;
    fx_wr16(fx->table + 6u, k);
    fx->table[8] = 4u;
    fx->table[9] = (uint8_t)((fx->comp_pages != 0u ? 1u : 0u) |
                             (fx->raw_pages != 0u ? 2u : 0u));
    fx_wr16(fx->table + 10u, 0u);
    fx_wr32(fx->table + 12u, fx->chunks);
    fx_wr64(fx->table + 16u, data_first_cluster);
    fx_wr32(fx->table + 24u, data_clusters);
    crc_fix_buf(fx->table, fx->table_len, fx->chunks);
    return 0;
}

/* ---------------- 数据生成器 ---------------- */

static uint64_t g_rng = 1u;

static uint32_t rng_next(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

static void gen_zero(uint8_t *p, uint32_t n, uint64_t seed)
{
    (void)seed;
    memset(p, 0, n);
}

static void gen_random(uint8_t *p, uint32_t n, uint64_t seed)
{
    uint32_t i;

    g_rng = (seed != 0u) ? seed : 1u;
    for (i = 0u; i < n; i++) {
        p[i] = (uint8_t)rng_next();
    }
}

static void gen_text(uint8_t *p, uint32_t n, uint64_t seed)
{
    static const char *word =
        "StFS v4 chunk read path: page 4096 / chunk K=4 / data run tight / index side table; ";
    uint32_t wl = (uint32_t)strlen(word);
    uint32_t i;
    uint32_t k = (uint32_t)(seed % wl);

    for (i = 0u; i < n; i++) {
        p[i] = (uint8_t)word[k];
        k++;
        if (k >= wl) {
            k = 0u;
        }
    }
}

static void gen_mixed(uint8_t *p, uint32_t n, uint64_t seed)
{
    uint32_t page;

    for (page = 0u; page * STFS_CR_PAGE_BYTES < n; page++) {
        uint32_t start = page * STFS_CR_PAGE_BYTES;
        uint32_t len = n - start;
        if (len > STFS_CR_PAGE_BYTES) {
            len = STFS_CR_PAGE_BYTES;
        }
        if ((page % 2u) == 0u) {
            gen_text(p + start, len, seed + page);
        } else {
            gen_random(p + start, len, seed + page * 7919u + 1u);
        }
    }
}

typedef void (*gen_fn)(uint8_t *, uint32_t, uint64_t);

/* ---------------- 共用 ---------------- */

static uint32_t fnv1a(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u;
    uint32_t i;

    for (i = 0u; i < n; i++) {
        h ^= (uint32_t)p[i];
        h *= 16777619u;
    }
    return h;
}

static int32_t fx_open(fixture_t *fx, stfs_cr_t *cr)
{
    return stfs_cr_open(fx->table, fx->table_len, fx->file_size, fx->data_len, cr);
}

/* ---------------- test 1：压缩入 → 解压出逐字节相同 ---------------- */

static void roundtrip_one(const char *cls, gen_fn gen, uint32_t chunks, uint32_t tail)
{
    static uint8_t src[FX_MAX_FILE + 8192u];
    static uint8_t dst[FX_MAX_FILE + 8192u];
    static uint8_t scratch[STFS_CR_PAGE_BYTES];
    static fixture_t fx;
    stfs_cr_t cr;
    uint32_t file_size = chunks * 16384u + tail;
    uint32_t pages = (file_size + 4095u) / 4096u;
    uint32_t want_chunks = (pages + 3u) / 4u;
    uint32_t got = 0u;
    uint32_t page;
    int32_t rc;
    char msg[192];

    gen(src, file_size, 0x1234567887654321u + chunks);
    rc = fx_build(&fx, src, file_size, 4u, 4096u);
    checkf(rc == 0, "fixture build failed (%u, %u)", (unsigned)rc, 0u);
    if (rc != 0) {
        return;
    }
    rc = fx_open(&fx, &cr);
    checkf(rc == STFS_CR_OK, "open failed (%u) cls=%u", (unsigned)rc, 0u);
    if (rc != STFS_CR_OK) {
        return;
    }
    checkf(cr.chunk_pages == 4u, "K must be 4 (got %u)", (unsigned)cr.chunk_pages, 0u);
    checkf(cr.chunk_count == want_chunks, "chunk_count %u != %u", (unsigned)cr.chunk_count,
           (unsigned)want_chunks);
    checkf(cr.page_count == pages, "page_count %u wrong", (unsigned)cr.page_count, 0u);

    memset(dst, 0xEE, sizeof(dst));
    rc = stfs_cr_read(&cr, fx.data, fx.data_len, 0u, file_size, dst, file_size, scratch, &got);
    checkf(rc == STFS_CR_OK, "full read failed (%u)", (unsigned)rc, 0u);
    checkf(got == file_size, "short read %u != %u", got, file_size);
    checkf(memcmp(src, dst, file_size) == 0, "roundtrip bytes differ (%u)",
           (unsigned)fnv1a(src, file_size), (unsigned)fnv1a(dst, file_size));

    /* 逐页解码（P3：页是解压单位） */
    for (page = 0u; page < cr.page_count; page++) {
        uint32_t len = 0u;
        uint32_t plen = fx_page_logical(file_size, page);
        rc = stfs_cr_page_decode(&cr, fx.data, fx.data_len, page, scratch,
                                 STFS_CR_PAGE_BYTES, &len);
        checkf(rc == STFS_CR_OK, "page %u decode failed (%u)", (unsigned)rc, page);
        checkf(len == plen, "page %u length %u wrong", (unsigned)page, len);
        checkf(memcmp(src + (uint64_t)page * 4096u, scratch, plen) == 0,
               "page %u bytes differ", (unsigned)page, 0u);
    }

    /* 非对齐 / 跨页 / 跨 chunk 的读 */
    {
        static const uint32_t offs[7] = {0u, 1u, 4095u, 4096u, 16381u, 16383u, 16384u};
        uint32_t i;
        for (i = 0u; i < 7u; i++) {
            uint32_t off = offs[i];
            uint32_t len = 777u;
            if (off >= file_size) {
                continue;
            }
            if (off + len > file_size) {
                len = file_size - off;
            }
            memset(dst, 0xEE, sizeof(dst));
            rc = stfs_cr_read(&cr, fx.data, fx.data_len, off, len, dst, len, scratch, &got);
            checkf(rc == STFS_CR_OK && got == len, "odd read failed (%u)", (unsigned)rc, off);
            checkf(memcmp(src + off, dst, len) == 0, "odd read %u bytes differ",
                   (unsigned)off, 0u);
        }
    }
    snprintf(msg, sizeof(msg), "RT %s chunks=%u file=%u stored=%u raw=%u comp=%u hash=%08x",
             cls, (unsigned)chunks, (unsigned)file_size, (unsigned)fx.data_len,
             (unsigned)fx.raw_pages, (unsigned)fx.comp_pages, (unsigned)fnv1a(src, file_size));
    printf("%s\n", msg);
}

static void test_cr_roundtrip(void)
{
    static const uint32_t counts[4] = {3u, 4u, 5u, 16u};
    uint32_t i;

    test_begin("test_cr_roundtrip");
    for (i = 0u; i < 4u; i++) {
        roundtrip_one("zero", gen_zero, counts[i], 0u);
        roundtrip_one("random", gen_random, counts[i], 0u);
        roundtrip_one("text", gen_text, counts[i], 0u);
        roundtrip_one("mixed", gen_mixed, counts[i], 0u);
    }
    /* 末页部分页：文件大小不是页整数倍 */
    roundtrip_one("zero", gen_zero, 3u, 1234u);
    roundtrip_one("text", gen_text, 5u, 1234u);
    roundtrip_one("mixed", gen_mixed, 5u, 1u);
}

/* ---------------- test 2：K=4 布局与跨 chunk 边界 ---------------- */

static void test_cr_chunk_counts(void)
{
    static uint8_t src[FX_MAX_FILE];
    static uint8_t dst[8192u];
    static uint8_t scratch[STFS_CR_PAGE_BYTES];
    static fixture_t fx;
    static const uint32_t counts[4] = {3u, 4u, 5u, 16u};
    uint32_t ci;

    test_begin("test_cr_chunk_counts");
    for (ci = 0u; ci < 4u; ci++) {
        uint32_t chunks = counts[ci];
        uint32_t file_size = chunks * 16384u;
        stfs_cr_t cr;
        uint32_t page;
        int32_t rc;

        gen_text(src, file_size, 7u + ci);
        rc = fx_build(&fx, src, file_size, 4u, 0u);
        checkf(rc == 0, "fixture build failed (%u, %u)", (unsigned)rc, chunks);
        rc = fx_open(&fx, &cr);
        checkf(rc == STFS_CR_OK, "open failed (%u) chunks=%u", (unsigned)rc, chunks);
        if (rc != STFS_CR_OK) {
            continue;
        }
        for (page = 0u; page < cr.page_count; page++) {
            uint32_t own = page / 4u;
            uint64_t off = 0u;
            uint32_t len = 0u;
            uint32_t raw = 0u;
            stfs_cr_desc_t d;

            rc = stfs_cr_page_stored(&cr, page, &off, &len, &raw);
            checkf(rc == STFS_CR_OK, "page %u stored failed (%u)", (unsigned)rc, page);
            rc = stfs_cr_desc(&cr, own, &d);
            checkf(rc == STFS_CR_OK, "desc %u failed (%u)", (unsigned)rc, own);
            checkf(off >= d.data_off && off + len <= d.data_off + d.stored_bytes,
                   "page %u outside its chunk (K=4)", (unsigned)page, 0u);
            if (own + 1u < cr.chunk_count) {
                stfs_cr_desc_t dn;
                rc = stfs_cr_desc(&cr, own + 1u, &dn);
                check(rc == STFS_CR_OK, "next desc failed");
                checkf(!(off >= dn.data_off && off < dn.data_off + dn.stored_bytes),
                       "page %u leaked into next chunk", (unsigned)page, 0u);
            }
        }
        /* 跨 chunk 边界读（边界 = 4 页 = 16384 B），每处读 1400 B 跨过去 */
        {
            uint32_t i;
            for (i = 1u; i < chunks; i++) {
                uint32_t off = i * 16384u - 700u;
                uint32_t got = 0u;
                memset(dst, 0xEE, sizeof(dst));
                rc = stfs_cr_read(&cr, fx.data, fx.data_len, off, 1400u, dst, 1400u,
                                  scratch, &got);
                checkf(rc == STFS_CR_OK && got == 1400u, "boundary read failed (%u)",
                       (unsigned)rc, i);
                checkf(memcmp(src + off, dst, 1400u) == 0,
                       "boundary %u bytes differ", (unsigned)i, 0u);
            }
        }
    }
}

/* ---------------- test 3：损坏如实分类拒绝 ---------------- */

static void expect_open(const fixture_t *fx, uint8_t *tbuf, uint32_t tlen, int32_t want,
                        const char *what)
{
    stfs_cr_t cr;
    char msg[192];
    int32_t rc = stfs_cr_open(tbuf, tlen, fx->file_size, fx->data_len, &cr);

    if (rc == want) {
        g_checks++;
        return;
    }
    snprintf(msg, sizeof(msg), "open %s: rc=%d want=%d", what, (int)rc, (int)want);
    check(0, msg);
}

static void test_cr_reject_corrupt(void)
{
    static uint8_t src[FX_MAX_FILE];
    static uint8_t dst[8192u];
    static uint8_t scratch[STFS_CR_PAGE_BYTES];
    static uint8_t tbuf[FX_TABLE_BYTES];
    static uint8_t zeros[128];
    static fixture_t fx;
    stfs_cr_t cr;
    uint32_t file_size = 5u * 16384u;
    uint32_t chunks;
    uint32_t page;
    uint32_t got = 0u;
    int32_t rc;

    test_begin("test_cr_reject_corrupt");
    gen_text(src, file_size, 3u);
    rc = fx_build(&fx, src, file_size, 4u, 0u);
    checkf(rc == 0, "fixture build failed (%u, %u)", (unsigned)rc, 0u);
    chunks = fx.chunks;

    /* ① 索引缺失：NULL / 全零 / 截断都必须是 CORRUPT，且不能落任何数据 */
    expect_open(&fx, NULL, 0u, STFS_CR_ERR_CORRUPT, "null table");
    memset(zeros, 0, sizeof(zeros));
    expect_open(&fx, zeros, sizeof(zeros), STFS_CR_ERR_CORRUPT, "zero table");
    expect_open(&fx, fx.table, STFS_CR_TABLE_HEADER_BYTES - 1u, STFS_CR_ERR_CORRUPT,
                "truncated header");

    /* ② 头字段逐项 */
    memcpy(tbuf, fx.table, fx.table_len);
    tbuf[0] = 'X';
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_CORRUPT, "bad magic");

    memcpy(tbuf, fx.table, fx.table_len);
    tbuf[4] = 2u;
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_NOT_SUPPORTED, "version 2");

    memcpy(tbuf, fx.table, fx.table_len);
    tbuf[5] = 13u;
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_NOT_SUPPORTED, "page_shift 13");

    memcpy(tbuf, fx.table, fx.table_len);
    fx_wr16(tbuf + 6u, 3u);
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_NOT_SUPPORTED, "K=3");

    memcpy(tbuf, fx.table, fx.table_len);
    tbuf[8] = 8u;
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_NOT_SUPPORTED, "entry_bytes 8");

    memcpy(tbuf, fx.table, fx.table_len);
    fx_wr16(tbuf + 10u, 1u);
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_CORRUPT, "reserved != 0");

    memcpy(tbuf, fx.table, fx.table_len);
    fx_wr32(tbuf + 12u, chunks + 1u);
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_CORRUPT, "chunk_count mismatch");

    memcpy(tbuf, fx.table, fx.table_len);
    fx_wr32(tbuf + 24u, fx_rd32(fx.table + 24u) + 1u);
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_CORRUPT, "data_clusters mismatch");

    memcpy(tbuf, fx.table, fx.table_len);
    tbuf[28] ^= 1u;
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_CORRUPT, "bad table crc");

    /* ③ 描述符链 */
    memcpy(tbuf, fx.table, fx.table_len);
    fx_wr64(tbuf + STFS_CR_TABLE_HEADER_BYTES, 1u);
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_CORRUPT, "desc data_off chain");

    memcpy(tbuf, fx.table, fx.table_len);
    fx_wr32(tbuf + STFS_CR_TABLE_HEADER_BYTES + 12u,
            fx_rd32(fx.table + STFS_CR_TABLE_HEADER_BYTES + 12u) + 1u);
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_CORRUPT, "desc index_off");

    memcpy(tbuf, fx.table, fx.table_len);
    fx_wr32(tbuf + STFS_CR_TABLE_HEADER_BYTES + 16u,
            fx_rd32(fx.table + STFS_CR_TABLE_HEADER_BYTES + 16u) + 4u);
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_CORRUPT, "desc index_bytes");

    memcpy(tbuf, fx.table, fx.table_len);
    fx_wr32(tbuf + STFS_CR_TABLE_HEADER_BYTES + 20u, 1u);
    crc_fix_buf(tbuf, fx.table_len, chunks);
    expect_open(&fx, tbuf, fx.table_len, STFS_CR_ERR_NOT_SUPPORTED, "desc codec flag");

    expect_open(&fx, fx.table, fx.table_len - 1u, STFS_CR_ERR_CORRUPT, "table truncated");

    /* ④ 正常打开后：越界 / 缓冲不足 / 存储字节没读够 / 解压流坏 */
    rc = fx_open(&fx, &cr);
    checkf(rc == STFS_CR_OK, "baseline open failed (%u)", (unsigned)rc, 0u);
    memset(dst, 0xCC, sizeof(dst));
    rc = stfs_cr_read(&cr, fx.data, fx.data_len, file_size, 16u, dst, 16u, scratch, &got);
    checkf(rc == STFS_CR_ERR_OUT_OF_RANGE, "read past EOF (%u)", (unsigned)rc, 0u);
    rc = stfs_cr_page_decode(&cr, fx.data, fx.data_len, 0u, dst, 16u, &got);
    checkf(rc == STFS_CR_ERR_BAD_ARG, "short dst accepted (%u)", (unsigned)rc, 0u);
    rc = stfs_cr_page_decode(&cr, fx.data, fx.data_len, cr.page_count, dst, 4096u, &got);
    checkf(rc == STFS_CR_ERR_OUT_OF_RANGE, "page out of range (%u)", (unsigned)rc, 0u);
    rc = stfs_cr_page_decode(&cr, fx.data, 1u, 0u, dst, 4096u, &got);
    checkf(rc == STFS_CR_ERR_SHORT, "short data accepted (%u)", (unsigned)rc, 0u);

    /* 找一页压缩页，把它的存储字节清零 ⇒ 非法 LZ4 流 ⇒ CORRUPT，且 dst 不动 */
    for (page = 0u; page < cr.page_count; page++) {
        uint64_t off = 0u;
        uint32_t len = 0u;
        uint32_t raw = 0u;
        rc = stfs_cr_page_stored(&cr, page, &off, &len, &raw);
        checkf(rc == STFS_CR_OK, "page %u stored failed (%u)", (unsigned)rc, page);
        if (raw == 0u) {
            memset(fx.data + off, 0, len);
            memset(dst, 0xCC, 4096u);
            rc = stfs_cr_page_decode(&cr, fx.data, fx.data_len, page, dst, 4096u, &got);
            checkf(rc == STFS_CR_ERR_CORRUPT, "illegal lz4 stream accepted (%u)",
                   (unsigned)rc, page);
            check(dst[0] == 0xCCu && dst[4095] == 0xCCu,
                  "failed decode wrote into caller buffer");
            break;
        }
    }
    check(page < cr.page_count, "fixture had no compressed page to corrupt");
}

/* ---------------- test 4：页对齐 4 KiB 读设备簇数 ---------------- */

static void test_cr_read_amp(void)
{
    static uint8_t src[FX_MAX_FILE];
    static fixture_t fx;
    static const uint32_t counts[2] = {4u, 16u};
    uint32_t ci;

    test_begin("test_cr_read_amp");
    for (ci = 0u; ci < 2u; ci++) {
        uint32_t file_size = counts[ci] * 16384u;
        stfs_cr_t cr;
        uint32_t page;
        uint32_t max_clusters = 0u;
        int32_t rc;

        gen_mixed(src, file_size, 11u + ci);
        rc = fx_build(&fx, src, file_size, 4u, 77u);
        checkf(rc == 0, "fixture build failed (%u, %u)", (unsigned)rc, counts[ci]);
        rc = fx_open(&fx, &cr);
        checkf(rc == STFS_CR_OK, "open failed (%u)", (unsigned)rc, 0u);
        if (rc != STFS_CR_OK) {
            continue;
        }
        for (page = 0u; page < cr.page_count; page++) {
            uint64_t first = 0u;
            uint32_t n = 0u;
            rc = stfs_cr_page_clusters(&cr, page, &first, &n);
            checkf(rc == STFS_CR_OK, "clusters failed (%u)", (unsigned)rc, page);
            checkf(n >= 1u && n <= 2u, "aligned 4 KiB read must touch <=2 clusters (got %u)",
                   n, page);
            checkf(first >= cr.data_first_cluster, "first cluster below data run (%u)",
                   (unsigned)first, 0u);
            if (n > max_clusters) {
                max_clusters = n;
            }
        }
        printf("AMP chunks=%u pages=%u max_clusters=%u raw=%u comp=%u padded=%u\n",
               (unsigned)counts[ci], (unsigned)cr.page_count, (unsigned)max_clusters,
               (unsigned)fx.raw_pages, (unsigned)fx.comp_pages, (unsigned)fx.padded_pages);
    }
}

/* ---------------- test 5：raw 页路径 ---------------- */

static void test_cr_raw_pages(void)
{
    static uint8_t src[FX_MAX_FILE];
    static uint8_t dst[FX_MAX_FILE];
    static uint8_t scratch[STFS_CR_PAGE_BYTES];
    static fixture_t fx;
    stfs_cr_t cr;
    uint32_t file_size = 5u * 16384u;
    uint32_t got = 0u;
    int32_t rc;

    test_begin("test_cr_raw_pages");
    gen_random(src, file_size, 0xDEADBEEFCAFEF00Dull);
    rc = fx_build(&fx, src, file_size, 4u, 0u);
    checkf(rc == 0, "fixture build failed (%u, %u)", (unsigned)rc, 0u);
    checkf(fx.raw_pages == 20u, "random corpus should store all 20 pages raw (got %u)",
           (unsigned)fx.raw_pages, 0u);
    checkf(fx.comp_pages == 0u, "random corpus must not claim compressed pages (%u)",
           (unsigned)fx.comp_pages, 0u);
    rc = fx_open(&fx, &cr);
    checkf(rc == STFS_CR_OK, "open failed (%u)", (unsigned)rc, 0u);
    if (rc != STFS_CR_OK) {
        return;
    }
    memset(dst, 0xEE, sizeof(dst));
    rc = stfs_cr_read(&cr, fx.data, fx.data_len, 0u, file_size, dst, file_size, scratch, &got);
    checkf(rc == STFS_CR_OK && got == file_size, "raw read failed (%u)", (unsigned)rc, 0u);
    checkf(memcmp(src, dst, file_size) == 0, "raw roundtrip bytes differ (%u)",
           (unsigned)fnv1a(src, file_size), (unsigned)fnv1a(dst, file_size));
    printf("RAW file=%u stored=%u raw_pages=%u padded=%u\n", (unsigned)file_size,
           (unsigned)fx.data_len, (unsigned)fx.raw_pages, (unsigned)fx.padded_pages);
}

int main(void)
{
    test_cr_roundtrip();
    test_cr_chunk_counts();
    test_cr_reject_corrupt();
    test_cr_read_amp();
    test_cr_raw_pages();
    printf("SUMMARY checks=%d failed=%d\n", g_checks, g_fail_total);
    return (g_fail_total == 0) ? 0 : 1;
}
