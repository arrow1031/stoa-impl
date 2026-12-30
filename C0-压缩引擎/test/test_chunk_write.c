/*
 * test_chunk_write.c — v4 压缩写侧最小切片独立测试（含变异自证）
 * ============================================================================
 * 判据（task-163 写侧卡）——每条都能被一个变异打成红：
 *   test_cw_roundtrip           压缩入 ⇒ 读侧解回**逐字节相同**（全零/文本/随机/混合 × 12/16/20/64 页
 *                               + 末页部分页），且产块必须带 handoff 标记 + 校验页数 == 页数
 *   test_cw_scale               K∈{1,2,4,8} 与 3/4/5/16 chunk 规模各走一遍；表字节数 == 精确公式
 *   test_cw_incompressible_skip 随机数据：如实 SKIP、省簇报 0、**不产块**（写过的输出区间被清零）
 *   test_cw_threshold_gate      省簇门槛（‰）有牙：门槛拉满 ⇒ 高压缩比样本也如实 SKIP
 *   test_cw_verify_teeth        读回校验有牙：数据/索引/表 CRC 各改一处 ⇒ 必被判 CORRUPT
 *   test_cw_padding_invariant   raw 4096 B 页的对齐 padding 分支必须被**走到**（不是纸面条款）
 *   test_cw_read_amp_4k         页对齐 4 KiB 读的设备簇数 ≤2（P4 几何判据，写侧布局自证）
 *   （卷闸门用例已迁包 20：本包不再测「这卷能不能读」，见文件内 test_cw_vol_gate 处的说明）
 *   test_cw_bad_args            参数/缓冲不合法 ⇒ 分类拒（不许半块、不许越界写）
 * 失败输出 `FAIL <test_name>: ...`，退出码 1。
 *
 * 注意：本文件的 fx_* 只是**测试脚手架**（造样本/算指纹/摆缓冲），不是产品写路径；
 * 产品写路径只有 `chunk_write.c` 一个实现点。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_write_internal.h"

#include "chunk_index_internal.h"
#include "chunk_read_internal.h"
#include "lz4_block_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FX_MAX_PAGES   72u
#define FX_MAX_FILE    (FX_MAX_PAGES * 4096u)
#define FX_DATA_BYTES  (FX_MAX_FILE + 8192u)
#define FX_TABLE_BYTES 65536u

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

static void checku(int cond, const char *what, unsigned got, unsigned want)
{
    g_checks++;
    if (!cond) {
        g_fail_cur++;
        g_fail_total++;
        printf("FAIL %s: %s (got %u want %u)\n", g_test_name, what, got, want);
    }
}

/* ---------------- 缓冲与样本脚手架 ---------------- */

typedef struct {
    uint8_t *src;
    uint8_t *copy;
    uint8_t *data;
    uint8_t *table;
    uint8_t *scratch;
    uint8_t *page_buf;
    uint8_t *read_buf;
    uint8_t *ws_raw;
    void *ws;
    stfs_cw_result_t last;
} fx_t;

static fx_t g_fx;

static void fx_init(void)
{
    g_fx.src = (uint8_t *)calloc(1u, FX_MAX_FILE);
    g_fx.copy = (uint8_t *)calloc(1u, FX_MAX_FILE);
    g_fx.data = (uint8_t *)calloc(1u, FX_DATA_BYTES);
    g_fx.table = (uint8_t *)calloc(1u, FX_TABLE_BYTES);
    g_fx.scratch = (uint8_t *)calloc(1u, STFS_CW_SCRATCH_BYTES);
    g_fx.page_buf = (uint8_t *)calloc(1u, STFS_CW_PAGE_BYTES);
    g_fx.read_buf = (uint8_t *)calloc(1u, 8192u);
    g_fx.ws_raw = (uint8_t *)calloc(1u, STFS_LZ4_WORKSPACE_BYTES + 8u);
    g_fx.ws = (void *)(((uintptr_t)g_fx.ws_raw + 3u) & ~(uintptr_t)3u);
    if (g_fx.src == NULL || g_fx.copy == NULL || g_fx.data == NULL ||
        g_fx.table == NULL || g_fx.scratch == NULL || g_fx.page_buf == NULL ||
        g_fx.read_buf == NULL || g_fx.ws_raw == NULL) {
        printf("FAIL alloc: out of memory\n");
        exit(1);
    }
}

/* 确定性伪随机（不用 stdlib rand：同一样本在任何机器上逐字节相同）。 */
static uint32_t fx_rand_state = 0x12345678u;

static void fx_srand(uint32_t seed)
{
    fx_rand_state = (seed != 0u) ? seed : 1u;
}

static uint32_t fx_rand(void)
{
    fx_rand_state ^= fx_rand_state << 13;
    fx_rand_state ^= fx_rand_state >> 17;
    fx_rand_state ^= fx_rand_state << 5;
    return fx_rand_state;
}

static void fx_fill_random(uint8_t *p, uint32_t n)
{
    uint32_t i;

    for (i = 0u; i < n; i++) {
        p[i] = (uint8_t)(fx_rand() >> 24);
    }
}

/* 高压缩比文本：JSON/日志形状（真实语料里最常见的那一类）。 */
static void fx_fill_text(uint8_t *p, uint32_t n)
{
    static const char *parts[5] = {
        "{\"op\":\"read\",\"inode\":", "}\n",
        "{\"op\":\"write\",\"inode\":", ",\"len\":4096,\"flags\":\"sync\"}",
        "2026-12-16T08:00:00Z stfs chunktable page "
    };
    uint32_t off = 0u;
    uint32_t i = 0u;

    while (off < n) {
        const char *s = parts[i % 5u];
        size_t len = strlen(s);
        size_t k;

        for (k = 0u; k < len && off < n; k++) {
            p[off++] = (uint8_t)s[k];
        }
        if (off < n) {
            p[off++] = (uint8_t)('0' + (int)(i % 10u));
        }
        if (off < n) {
            p[off++] = (uint8_t)' ';
        }
        i++;
    }
}

enum { FX_ZERO = 0, FX_TEXT = 1, FX_RAND = 2, FX_MIX = 3 };

static void fx_make_sample(uint32_t file_size, int kind, uint32_t seed)
{
    uint32_t page;
    uint32_t pages = (file_size + 4095u) / 4096u;

    memset(g_fx.src, 0, file_size);
    fx_srand(seed);
    for (page = 0u; page < pages; page++) {
        uint32_t off = page * 4096u;
        uint32_t logical = (file_size - off >= 4096u) ? 4096u : (file_size - off);
        int use = kind;

        if (kind == FX_MIX) {
            use = ((page % 2u) == 0u) ? FX_TEXT : FX_RAND;
        }
        if (use == FX_ZERO) {
            memset(g_fx.src + off, 0, logical);
        } else if (use == FX_TEXT) {
            fx_fill_text(g_fx.src + off, logical);
        } else {
            fx_fill_random(g_fx.src + off, logical);
        }
    }
}

static uint32_t fx_crc32c(const uint8_t *p, uint32_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;
    uint32_t b;

    for (i = 0u; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (b = 0u; b < 8u; b++) {
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static void fx_opts(stfs_cw_options_t *o, uint32_t k, uint32_t min_permille)
{
    memset(o, 0, sizeof(*o));
    o->struct_size = (uint32_t)sizeof(*o);
    o->chunk_pages = k;
    o->data_first_cluster = 0u;
    o->min_saving_permille = min_permille;
    o->flags = 0u;
}

static void fx_io(stfs_cw_io_t *io)
{
    memset(io, 0, sizeof(*io));
    io->data_out = g_fx.data;
    io->data_cap = FX_DATA_BYTES;
    io->table_out = g_fx.table;
    io->table_cap = FX_TABLE_BYTES;
    io->scratch = g_fx.scratch;
    io->scratch_cap = STFS_CW_SCRATCH_BYTES;
    io->page_buf = g_fx.page_buf;
    io->page_buf_cap = STFS_CW_PAGE_BYTES;
    io->lz4_workspace = g_fx.ws;
    io->lz4_workspace_bytes = STFS_LZ4_WORKSPACE_BYTES;
}

/* 产块一次：样本已经在 g_fx.src（file_size 字节）里。 */
static int32_t fx_produce(uint32_t file_size, uint32_t k, uint32_t min_permille)
{
    stfs_cw_options_t o;
    stfs_cw_io_t io;

    fx_opts(&o, k, min_permille);
    fx_io(&io);
    memset(&g_fx.last, 0, sizeof(g_fx.last));
    /* 输出缓冲先铺哨兵：SKIP/失败时用来证明「没有留下半块」。 */
    memset(g_fx.data, 0xCC, FX_DATA_BYTES);
    memset(g_fx.table, 0xCC, FX_TABLE_BYTES);
    return stfs_cw_compress(g_fx.src, file_size, &o, &io, &g_fx.last);
}

static const char *fx_kind_name(int kind)
{
    switch (kind) {
    case FX_ZERO: return "zero";
    case FX_TEXT: return "text";
    case FX_RAND: return "rand";
    default: return "mix";
    }
}

static void fx_row(int kind, uint32_t file_size, uint32_t k, int32_t rc)
{
    const stfs_cw_result_t *r = &g_fx.last;

    printf("CASE kind=%-4s file=%6u k=%u rc=%2d pages=%3u chunks=%3u raw=%3u comp=%3u pad=%2u"
           " data=%6u table=%5u clusters=%3u/%3u saved=%3u%%o verify=%3u maxcl=%u handoff=%u\n",
           fx_kind_name(kind), (unsigned)file_size, (unsigned)k, (int)rc,
           (unsigned)r->page_count, (unsigned)r->chunk_count, (unsigned)r->raw_pages,
           (unsigned)r->comp_pages, (unsigned)r->padded_pages, (unsigned)r->data_bytes,
           (unsigned)r->table_bytes, (unsigned)r->data_clusters,
           (unsigned)r->orig_clusters, (unsigned)r->saved_permille,
           (unsigned)r->verify_pages, (unsigned)r->max_read_clusters,
           (unsigned)r->handoff_ready);
}

/* 区间读（跨页、非对齐）与源比对：用读侧 stfs_cr_read。 */
static int fx_interval_read_ok(uint32_t file_size)
{
    stfs_cr_t cr;
    static const uint32_t lens[4] = { 1u, 777u, 4096u, 4097u };
    static const uint32_t frac[6] = { 0u, 1u, 4095u, 16381u, 16383u, 16384u };
    uint32_t li;
    uint32_t fi;

    if (stfs_cr_open(g_fx.table, g_fx.last.table_bytes, file_size, g_fx.last.data_bytes,
                     &cr) != STFS_CR_OK) {
        return 0;
    }
    for (li = 0u; li < 4u; li++) {
        uint32_t len = lens[li];

        for (fi = 0u; fi < 6u; fi++) {
            uint64_t off = (uint64_t)frac[fi];
            uint32_t got = 0u;

            if (len > file_size) {
                continue;
            }
            if (off + (uint64_t)len > (uint64_t)file_size) {
                off = (uint64_t)(file_size - len);
            }
            if (stfs_cr_read(&cr, g_fx.data, g_fx.last.data_bytes, off, len,
                             g_fx.read_buf, 8192u, g_fx.page_buf, &got) != STFS_CR_OK) {
                return 0;
            }
            if (got != len) {
                return 0;
            }
            if (memcmp(g_fx.read_buf, g_fx.src + (uint32_t)off, len) != 0) {
                return 0;
            }
        }
    }
    return 1;
}

/* 产块成功后的通用断言：结构/读数/原文不变性。 */
static void fx_assert_produced(uint32_t file_size, uint32_t k)
{
    const stfs_cw_result_t *r = &g_fx.last;
    uint32_t need = stfs_cw_table_bytes_needed(file_size, k);

    check(r->handoff_ready == 1u, "handoff_ready must be 1 after a verified produce");
    checku(r->verify_pages == r->page_count, "verify must cover every page",
           (unsigned)r->verify_pages, (unsigned)r->page_count);
    check(r->bad_offset == STFS_CW_NO_BAD_OFFSET, "bad_offset must stay the sentinel");
    check(r->max_read_clusters <= 2u, "page-aligned 4 KiB read must touch <=2 clusters");
    checku(r->table_bytes == need, "table bytes must match the exact formula",
           (unsigned)r->table_bytes, (unsigned)need);
    check(r->data_bytes > 0u, "data_bytes must be > 0 for a produced block");
    checku(r->raw_pages + r->comp_pages == r->page_count,
           "raw+comp pages must cover every page",
           (unsigned)(r->raw_pages + r->comp_pages), (unsigned)r->page_count);
    checku(r->chunk_count == (r->page_count + k - 1u) / k,
           "chunk_count must be ceil(pages/k)", (unsigned)r->chunk_count,
           (unsigned)((r->page_count + k - 1u) / k));
    checku(r->source_crc32c == fx_crc32c(g_fx.src, file_size),
           "source crc must equal the source's", (unsigned)r->source_crc32c,
           (unsigned)fx_crc32c(g_fx.src, file_size));
    check(memcmp(g_fx.src, g_fx.copy, file_size) == 0,
          "source bytes must be untouched by the writer");
    check(g_fx.table[0] == (uint8_t)'C' && g_fx.table[1] == (uint8_t)'K' &&
          g_fx.table[2] == (uint8_t)'I' && g_fx.table[3] == (uint8_t)'4',
          "table magic must be CKI4");
    {
        stfs_cr_t cr;
        check(stfs_cr_open(g_fx.table, r->table_bytes, file_size, r->data_bytes, &cr)
              == STFS_CR_OK, "read side must open the produced table");
        checku(cr.chunk_pages == k, "read side must see the same K",
               (unsigned)cr.chunk_pages, (unsigned)k);
        checku(cr.data_clusters == r->data_clusters, "data_clusters must agree",
               (unsigned)cr.data_clusters, (unsigned)r->data_clusters);
    }
}

/* ---------------- 用例 ---------------- */

static void test_cw_roundtrip(void)
{
    static const struct {
        int kind;
        uint32_t pages;
        uint32_t extra;
    } cases[16] = {
        { FX_ZERO, 12u, 0u }, { FX_TEXT, 12u, 0u }, { FX_RAND, 12u, 0u }, { FX_MIX, 12u, 0u },
        { FX_ZERO, 16u, 0u }, { FX_TEXT, 16u, 0u }, { FX_RAND, 16u, 0u }, { FX_MIX, 16u, 0u },
        { FX_ZERO, 20u, 0u }, { FX_TEXT, 20u, 0u }, { FX_MIX, 20u, 0u },
        { FX_ZERO, 64u, 0u }, { FX_TEXT, 64u, 0u }, { FX_MIX, 64u, 0u },
        { FX_TEXT, 12u, 1234u }, { FX_MIX, 16u, 1u }
    };
    uint32_t i;

    test_begin("test_cw_roundtrip");
    for (i = 0u; i < 16u; i++) {
        uint32_t file_size = cases[i].pages * 4096u + cases[i].extra;
        int32_t rc;

        fx_make_sample(file_size, cases[i].kind, 0x5F5Fu + i);
        memcpy(g_fx.copy, g_fx.src, file_size);
        rc = fx_produce(file_size, 4u, 250u);
        fx_row(cases[i].kind, file_size, 4u, rc);
        if (cases[i].kind == FX_RAND) {
            checku(rc == STFS_CW_SKIP, "pure random must be reported as SKIP",
                   (unsigned)rc, (unsigned)STFS_CW_SKIP);
            check(g_fx.last.handoff_ready == 0u, "SKIP must not mark handoff");
            check(g_fx.last.data_bytes == 0u && g_fx.last.table_bytes == 0u,
                  "SKIP must not produce a block");
            check(g_fx.last.saved_permille == 0u, "incompressible must report 0 saved");
            continue;
        }
        checku(rc == STFS_CW_OK, "high-compression sample must produce a block",
               (unsigned)rc, (unsigned)STFS_CW_OK);
        if (rc != STFS_CW_OK) {
            continue;
        }
        fx_assert_produced(file_size, 4u);
        if (cases[i].kind == FX_ZERO || cases[i].kind == FX_TEXT) {
            checku(g_fx.last.saved_permille >= 250u,
                   "high-compression sample must save >=25% clusters",
                   (unsigned)g_fx.last.saved_permille, 250u);
        }
        check(fx_interval_read_ok(file_size),
              "interval reads (cross-page, unaligned) must match the source");
    }
}

static void test_cw_scale(void)
{
    static const uint32_t ks[4] = { 1u, 2u, 4u, 8u };
    static const uint32_t chunk_counts[4] = { 3u, 4u, 5u, 16u };
    uint32_t ki;
    uint32_t ci;

    test_begin("test_cw_scale");
    for (ki = 0u; ki < 4u; ki++) {
        for (ci = 0u; ci < 4u; ci++) {
            uint32_t pages = chunk_counts[ci] * ks[ki];
            uint32_t file_size = pages * 4096u;
            int32_t rc;

            if (pages > FX_MAX_PAGES) {
                continue;
            }
            fx_make_sample(file_size, FX_TEXT, 0x9100u + ki * 16u + ci);
            memcpy(g_fx.copy, g_fx.src, file_size);
            rc = fx_produce(file_size, ks[ki], 250u);
            fx_row(FX_TEXT, file_size, ks[ki], rc);
            checku(rc == STFS_CW_OK, "text sample must produce for every K",
                   (unsigned)rc, (unsigned)STFS_CW_OK);
            if (rc == STFS_CW_OK) {
                fx_assert_produced(file_size, ks[ki]);
            }
        }
    }
}

static void test_cw_incompressible_skip(void)
{
    uint32_t file_size = 32u * 4096u;
    uint32_t need;
    uint32_t i;
    int32_t rc;

    test_begin("test_cw_incompressible_skip");
    fx_make_sample(file_size, FX_RAND, 0xDEADu);
    memcpy(g_fx.copy, g_fx.src, file_size);
    need = stfs_cw_table_bytes_needed(file_size, 4u);
    rc = fx_produce(file_size, 4u, 250u);
    fx_row(FX_RAND, file_size, 4u, rc);
    checku(rc == STFS_CW_SKIP, "random data must be reported as SKIP",
           (unsigned)rc, (unsigned)STFS_CW_SKIP);
    checku(g_fx.last.data_bytes == 0u, "SKIP must zero data_bytes",
           (unsigned)g_fx.last.data_bytes, 0u);
    checku(g_fx.last.table_bytes == 0u, "SKIP must zero table_bytes",
           (unsigned)g_fx.last.table_bytes, 0u);
    checku(g_fx.last.saved_permille == 0u, "SKIP must report 0 saved",
           (unsigned)g_fx.last.saved_permille, 0u);
    check(g_fx.last.handoff_ready == 0u, "SKIP must not mark handoff");
    /* 「不产块」要能被看见：写过的区间必须被清零（哨兵 0xCC 不许留下）。 */
    {
        int dirty_data = 0;
        int dirty_table = 0;

        for (i = 0u; i < file_size; i++) {
            if (g_fx.data[i] != 0u) {
                dirty_data = 1;
                break;
            }
        }
        for (i = 0u; i < need; i++) {
            if (g_fx.table[i] != 0u) {
                dirty_table = 1;
                break;
            }
        }
        check(dirty_data == 0, "SKIP must leave no block in the data buffer");
        check(dirty_table == 0, "SKIP must leave no table in the table buffer");
    }
    check(memcmp(g_fx.src, g_fx.copy, file_size) == 0, "SKIP must not touch the source");
}

static void test_cw_threshold_gate(void)
{
    uint32_t file_size = 16u * 4096u;
    int32_t rc;

    test_begin("test_cw_threshold_gate");
    fx_make_sample(file_size, FX_TEXT, 0x777u);
    memcpy(g_fx.copy, g_fx.src, file_size);
    rc = fx_produce(file_size, 4u, 1000u);
    fx_row(FX_TEXT, file_size, 4u, rc);
    checku(rc == STFS_CW_SKIP, "a 1000 permille bar must refuse any real sample",
           (unsigned)rc, (unsigned)STFS_CW_SKIP);
    check(g_fx.last.data_bytes == 0u && g_fx.last.table_bytes == 0u,
          "refusing on the bar must not produce a block");
    rc = fx_produce(file_size, 4u, 1u);
    checku(rc == STFS_CW_OK, "a 1 permille bar must accept the same sample",
           (unsigned)rc, (unsigned)STFS_CW_OK);
    if (rc == STFS_CW_OK) {
        fx_assert_produced(file_size, 4u);
    }
}

static void test_cw_verify_teeth(void)
{
    uint32_t file_size = 16u * 4096u;
    uint32_t pages = 0u;
    uint32_t bad = STFS_CW_NO_BAD_OFFSET;
    uint32_t maxcl = 0u;
    int32_t rc;
    uint8_t saved_byte;

    test_begin("test_cw_verify_teeth");
    fx_make_sample(file_size, FX_TEXT, 0x4242u);
    memcpy(g_fx.copy, g_fx.src, file_size);
    rc = fx_produce(file_size, 4u, 250u);
    checku(rc == STFS_CW_OK, "teeth fixture must produce", (unsigned)rc, (unsigned)STFS_CW_OK);
    if (rc != STFS_CW_OK) {
        return;
    }
    /* ① 原封不动的产出必须过校验。 */
    rc = stfs_cw_verify(g_fx.table, g_fx.last.table_bytes, g_fx.data, g_fx.last.data_bytes,
                        g_fx.src, file_size, g_fx.page_buf, STFS_CW_PAGE_BYTES,
                        &pages, &bad, &maxcl);
    checku(rc == STFS_CW_OK, "intact block must pass verification", (unsigned)rc, 0u);
    checku(pages == g_fx.last.page_count, "intact block must check every page",
           (unsigned)pages, (unsigned)g_fx.last.page_count);
    /* ② 改一个存储字节 ⇒ 必须判坏，并指出位置。 */
    saved_byte = g_fx.data[3];
    g_fx.data[3] = (uint8_t)(saved_byte ^ 0xFFu);
    rc = stfs_cw_verify(g_fx.table, g_fx.last.table_bytes, g_fx.data, g_fx.last.data_bytes,
                        g_fx.src, file_size, g_fx.page_buf, STFS_CW_PAGE_BYTES,
                        &pages, &bad, &maxcl);
    checku(rc == STFS_CW_ERR_CORRUPT, "a flipped stored byte must be CORRUPT",
           (unsigned)rc, (unsigned)STFS_CW_ERR_CORRUPT);
    check(bad < file_size, "a flipped stored byte must report a bad offset");
    g_fx.data[3] = saved_byte;
    /* ③ 改表 CRC ⇒ 必须判坏。 */
    saved_byte = g_fx.table[28];
    g_fx.table[28] = (uint8_t)(saved_byte ^ 0x01u);
    rc = stfs_cw_verify(g_fx.table, g_fx.last.table_bytes, g_fx.data, g_fx.last.data_bytes,
                        g_fx.src, file_size, g_fx.page_buf, STFS_CW_PAGE_BYTES,
                        &pages, &bad, &maxcl);
    checku(rc != STFS_CW_OK, "a broken table CRC must be rejected",
           (unsigned)rc, (unsigned)STFS_CW_OK);
    g_fx.table[28] = saved_byte;
    /* ④ 改一条索引条目（第一页 len 加 1）⇒ 必须判坏。 */
    {
        uint32_t blob = 32u + g_fx.last.chunk_count * 24u;
        uint32_t entry = blob + 24u;
        uint16_t lenf = (uint16_t)((uint16_t)g_fx.table[entry + 2u] |
                                   ((uint16_t)g_fx.table[entry + 3u] << 8));
        uint32_t raw = (lenf & 0x8000u);
        uint32_t len = lenf & 0x1FFFu;
        uint16_t broken = (uint16_t)((len > 1u ? (len - 1u) : (len + 1u)) | raw);

        g_fx.table[entry + 2u] = (uint8_t)(broken & 0xFFu);
        g_fx.table[entry + 3u] = (uint8_t)((broken >> 8) & 0xFFu);
        rc = stfs_cw_verify(g_fx.table, g_fx.last.table_bytes, g_fx.data,
                            g_fx.last.data_bytes, g_fx.src, file_size,
                            g_fx.page_buf, STFS_CW_PAGE_BYTES, &pages, &bad, &maxcl);
        checku(rc != STFS_CW_OK, "a broken index entry must be rejected",
               (unsigned)rc, (unsigned)STFS_CW_OK);
        g_fx.table[entry + 2u] = (uint8_t)(lenf & 0xFFu);
        g_fx.table[entry + 3u] = (uint8_t)((lenf >> 8) & 0xFFu);
    }
}

static void test_cw_padding_invariant(void)
{
    uint32_t file_size = 6u * 4096u;
    uint32_t trim;
    int found = 0;

    test_begin("test_cw_padding_invariant");
    /* 页 0 = 近不可压（末尾复制开头 trim 字节 ⇒ LZ4 只省几个字节 ⇒ 压缩长落在 4081..4087），
     * 页 1 = 纯随机（必走 raw 4096）。这样页 1 的起点会落在簇边界前 1..7 字节，
     * **必然**触发 ≤7 B 对齐 padding —— 这支分支不许只在纸面上存在。 */
    for (trim = 4u; trim <= 96u && found == 0; trim++) {
        uint32_t page;
        int32_t rc;

        fx_make_sample(file_size, FX_TEXT, 0x1000u + trim);
        fx_srand(0x2200u + trim);
        fx_fill_random(g_fx.src, 4096u);
        memcpy(g_fx.src + 4096u - trim, g_fx.src, trim);
        fx_fill_random(g_fx.src + 4096u, 4096u);
        memcpy(g_fx.copy, g_fx.src, file_size);
        rc = fx_produce(file_size, 4u, 1u);
        if (rc != STFS_CW_OK || g_fx.last.padded_pages == 0u) {
            continue;
        }
        found = 1;
        printf("PAD trim=%u", (unsigned)trim);
        fx_row(FX_MIX, file_size, 4u, rc);
        fx_assert_produced(file_size, 4u);
        {
            stfs_cr_t cr;
            uint64_t prev_end = 0ull;
            uint32_t gaps = 0u;

            if (stfs_cr_open(g_fx.table, g_fx.last.table_bytes, file_size,
                             g_fx.last.data_bytes, &cr) == STFS_CR_OK) {
                for (page = 0u; page < cr.page_count; page++) {
                    uint64_t off = 0ull;
                    uint32_t len = 0u;
                    uint32_t raw = 0u;
                    uint64_t i;

                    if (stfs_cr_page_stored(&cr, page, &off, &len, &raw) != STFS_CR_OK) {
                        break;
                    }
                    if (off > prev_end) {
                        int all_zero = 1;

                        gaps++;
                        for (i = prev_end; i < off; i++) {
                            if (g_fx.data[i] != 0u) {
                                all_zero = 0;
                            }
                        }
                        check(all_zero, "alignment padding bytes must be zero");
                        check(off - prev_end <= STFS_CW_MAX_PADDING,
                              "alignment padding must never exceed 7 bytes");
                    }
                    prev_end = off + (uint64_t)len;
                }
            }
            checku(gaps > 0u, "the produced block must actually contain a padding gap",
                   (unsigned)gaps, 1u);
        }
    }
    checku(found, "padding branch must be exercised by some sample", (unsigned)found, 1u);
}

static void test_cw_read_amp_4k(void)
{
    uint32_t file_size = 16u * 4096u;
    stfs_cr_t cr;
    uint32_t page;
    uint32_t comp_seen = 0u;
    uint32_t raw_seen = 0u;
    int32_t rc;

    test_begin("test_cw_read_amp_4k");
    fx_make_sample(file_size, FX_MIX, 0x3131u);
    memcpy(g_fx.copy, g_fx.src, file_size);
    rc = fx_produce(file_size, 4u, 250u);
    checku(rc == STFS_CW_OK, "mixed sample must produce", (unsigned)rc, (unsigned)STFS_CW_OK);
    if (rc != STFS_CW_OK) {
        return;
    }
    rc = stfs_cr_open(g_fx.table, g_fx.last.table_bytes, file_size, g_fx.last.data_bytes, &cr);
    checku(rc == STFS_CR_OK, "read side must open", (unsigned)rc, (unsigned)STFS_CR_OK);
    if (rc != STFS_CR_OK) {
        return;
    }
    for (page = 0u; page < cr.page_count; page++) {
        uint64_t first = 0ull;
        uint32_t clusters = 0u;
        uint64_t off = 0ull;
        uint32_t len = 0u;
        uint32_t raw = 0u;

        checku(stfs_cr_page_clusters(&cr, page, &first, &clusters) == STFS_CR_OK,
               "page clusters must resolve", 0u, 0u);
        checku(clusters <= 2u, "a page-aligned 4 KiB read must touch <=2 clusters",
               (unsigned)clusters, 2u);
        checku(stfs_cr_page_stored(&cr, page, &off, &len, &raw) == STFS_CR_OK,
               "page stored range must resolve", 0u, 0u);
        if (raw != 0u) {
            raw_seen++;
            checku(len == 4096u, "a raw full page must store exactly 4096 bytes",
                   (unsigned)len, 4096u);
        } else {
            comp_seen++;
            checku(len <= STFS_CW_COMPRESSED_PAGE_MAX,
                   "a compressed page must stay <= 4088 bytes", (unsigned)len,
                   STFS_CW_COMPRESSED_PAGE_MAX);
        }
    }
    check(comp_seen > 0u && raw_seen > 0u, "mixed sample must exercise both page kinds");
}

/* ★task-200：`test_cw_vol_gate` 已随卷闸门一起迁到包 20（`20-兼容层与安全路径/test/test_volhead.c`
 * 的 7 格用例 + 4 条变异）。本包不再测「这卷能不能读」——那是格式语义，判断唯一实现在 20。 */

static void test_cw_bad_args(void)
{
    stfs_cw_options_t o;
    stfs_cw_io_t io;
    stfs_cw_result_t r;
    uint32_t file_size = 3u * 4096u;

    test_begin("test_cw_bad_args");
    fx_make_sample(file_size, FX_TEXT, 0x999u);
    fx_opts(&o, 4u, 250u);
    fx_io(&io);
    checku(stfs_cw_compress(NULL, file_size, &o, &io, &r) == STFS_CW_ERR_BAD_ARG,
           "NULL src must be BAD_ARG", 0u, 0u);
    checku(stfs_cw_compress(g_fx.src, 0u, &o, &io, &r) == STFS_CW_ERR_BAD_ARG,
           "zero length must be BAD_ARG", 0u, 0u);
    checku(stfs_cw_compress(g_fx.src, file_size, &o, &io, NULL) == STFS_CW_ERR_BAD_ARG,
           "NULL result must be BAD_ARG", 0u, 0u);
    fx_opts(&o, 3u, 250u);
    checku(stfs_cw_compress(g_fx.src, file_size, &o, &io, &r) ==
           STFS_CW_ERR_NOT_SUPPORTED, "K=3 must be NOT_SUPPORTED", 0u, 0u);
    fx_opts(&o, 4u, 250u);
    o.flags = 1u;
    checku(stfs_cw_compress(g_fx.src, file_size, &o, &io, &r) == STFS_CW_ERR_BAD_ARG,
           "reserved flags must be BAD_ARG", 0u, 0u);
    fx_opts(&o, 4u, 250u);
    {
        stfs_cw_io_t bad = io;

        bad.scratch_cap = 64u;
        checku(stfs_cw_compress(g_fx.src, file_size, &o, &bad, &r) == STFS_CW_ERR_BAD_ARG,
               "tiny scratch must be BAD_ARG", 0u, 0u);
        bad = io;
        bad.table_cap = 64u;
        checku(stfs_cw_compress(g_fx.src, file_size, &o, &bad, &r) == STFS_CW_ERR_NO_SPACE,
               "tiny table buffer must be NO_SPACE", 0u, 0u);
        bad = io;
        bad.data_cap = file_size - 1u;
        checku(stfs_cw_compress(g_fx.src, file_size, &o, &bad, &r) == STFS_CW_ERR_NO_SPACE,
               "data buffer below file size must be NO_SPACE", 0u, 0u);
        bad = io;
        bad.lz4_workspace = NULL;
        checku(stfs_cw_compress(g_fx.src, file_size, &o, &bad, &r) ==
               STFS_CW_ERR_WORKSPACE, "missing LZ4 workspace must be WORKSPACE", 0u, 0u);
        bad = io;
        bad.lz4_workspace = g_fx.ws_raw;
        if ((((uintptr_t)g_fx.ws_raw) & 3u) != 0u) {
            checku(stfs_cw_compress(g_fx.src, file_size, &o, &bad, &r) ==
                   STFS_CW_ERR_WORKSPACE, "misaligned workspace must be WORKSPACE", 0u, 0u);
        }
    }
    checku(stfs_cw_verify(NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, NULL, NULL) ==
           STFS_CW_ERR_BAD_ARG, "verify with NULL must be BAD_ARG", 0u, 0u);
}

int main(void)
{
    fx_init();
    test_cw_roundtrip();
    test_cw_scale();
    test_cw_incompressible_skip();
    test_cw_threshold_gate();
    test_cw_verify_teeth();
    test_cw_padding_invariant();
    test_cw_read_amp_4k();
    test_cw_bad_args();
    printf("SUMMARY checks=%d failed=%d\n", g_checks, g_fail_total);
    return (g_fail_total == 0) ? 0 : 1;
}