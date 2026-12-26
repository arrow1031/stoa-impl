/*
 * test_chunk_index.c — v4 页级 chunk 索引独立测试（含变异自证）
 * ============================================================================
 * 判据：
 *   test_index_roundtrip     编码/解码逐字段、8 页上限、buffer 边界
 *   test_index_variable_pages N=1..8 可变 K 的编码长度/页数/偏移连续
 *   test_index_reject_corrupt 魔数/版本/page_shift/CRC/保留位/条目/截断逐条拒
 *   test_index_locate        物理簇换算：页对齐 4 KiB 读 ≤2 簇；整 chunk 读 = stored_clusters
 *   test_index_read_amp      页对齐读放大硬判据（去掉索引 ⇒ 变异必红）
 * 失败输出 `FAIL <test_name>: ...`，退出码 1。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_index_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void pages_from_lengths(const uint32_t *lens, uint32_t n, stfs_ci_page_t *pages)
{
    uint32_t i;
    uint32_t off = 0u;
    for (i = 0u; i < n; i++) {
        pages[i].off = off;
        pages[i].length = lens[i];
        pages[i].raw = (i % 3u == 1u) ? 1u : 0u;
        off += lens[i];
    }
}

static void test_index_roundtrip(void)
{
    static const uint32_t lens[8] = {2048u, 4096u, 1u, 3968u, 3000u, 512u, 4096u, 7u};
    stfs_ci_page_t pages[8];
    uint8_t blob[STFS_CI_HEADER_BYTES + 8u * STFS_CI_ENTRY_BYTES + 8u];
    uint32_t n = 0u;
    stfs_ci_view_t view;
    uint32_t i, off = 0u;
    int32_t rc;

    test_begin("test_index_roundtrip");
    pages_from_lengths(lens, 8u, pages);
    memset(blob, 0xA5, sizeof(blob));
    rc = stfs_ci_encode(pages, 8u, blob, sizeof(blob), &n);
    check(rc == STFS_CI_OK, "encode 8 pages failed");
    check(n == stfs_ci_encoded_bytes(8u), "encoded bytes mismatch");
    check(blob[0] == 'C' && blob[1] == 'I' && blob[2] == 'X' && blob[3] == '4', "magic mismatch");
    check(blob[4] == 1u && blob[5] == 12u, "version/page_shift mismatch");
    rc = stfs_ci_decode(blob, n, &view);
    check(rc == STFS_CI_OK, "decode encode output failed");
    check(view.page_count == 8u && view.stored_bytes == 2048u + 4096u + 1u + 3968u + 3000u + 512u + 4096u + 7u, "decoded totals mismatch");
    check((view.flags & 1u) != 0u && (view.flags & 2u) != 0u, "flags missing comp/raw marker");
    for (i = 0u; i < 8u; i++) {
        uint32_t eoff = 0u, elen = 0u, raw = 0u;
        rc = stfs_ci_page(&view, i, &eoff, &elen, &raw);
        check(rc == STFS_CI_OK, "page view failed");
        check(eoff == off && elen == lens[i], "page entry offset/length mismatch");
        check(raw == (pages[i].raw), "page raw flag mismatch");
        off += elen;
    }
    /* buffer 太小 / 参数非法。 */
    rc = stfs_ci_encode(pages, 8u, blob, STFS_CI_HEADER_BYTES + 8u * STFS_CI_ENTRY_BYTES - 1u, &n);
    check(rc == STFS_CI_ERR_BUFFER_SMALL, "short buffer accepted");
    rc = stfs_ci_encode(NULL, 8u, blob, sizeof(blob), &n);
    check(rc == STFS_CI_ERR_BAD_ARG, "NULL pages accepted");
    pages[0].length = 0u;
    rc = stfs_ci_encode(pages, 8u, blob, sizeof(blob), &n);
    check(rc == STFS_CI_ERR_BAD_ARG, "zero-length page accepted");
    pages[0].length = 4097u;
    rc = stfs_ci_encode(pages, 8u, blob, sizeof(blob), &n);
    check(rc == STFS_CI_ERR_BAD_ARG, "oversized page accepted");
}

static void test_index_variable_pages(void)
{
    uint8_t blob[STFS_CI_HEADER_BYTES + 8u * STFS_CI_ENTRY_BYTES];
    stfs_ci_page_t pages[8];
    uint32_t n;
    uint32_t i;

    test_begin("test_index_variable_pages");
    for (n = 1u; n <= 8u; n++) {
        stfs_ci_view_t view;
        uint32_t out_len = 0u;
        uint32_t want = stfs_ci_encoded_bytes(n);
        int32_t rc;
        { uint32_t o = 0u; for (i = 0u; i < n; i++) { pages[i].off = o; pages[i].length = 1u + i * 400u + n; pages[i].raw = 0u; o += pages[i].length; } }
        rc = stfs_ci_encode(pages, n, blob, sizeof(blob), &out_len);
        check(rc == STFS_CI_OK && out_len == want, "encode variable page count failed");
        rc = stfs_ci_decode(blob, out_len, &view);
        check(rc == STFS_CI_OK && view.page_count == n, "decode variable page count failed");
    }
    check(stfs_ci_encoded_bytes(0u) == 0u && stfs_ci_encoded_bytes(9u) == 0u, "encoded_bytes bounds wrong");
}

static void test_index_reject_corrupt(void)
{
    static const uint32_t lens[4] = {1000u, 2000u, 3000u, 12u};
    stfs_ci_page_t pages[4];
    uint8_t good[STFS_CI_HEADER_BYTES + 4u * STFS_CI_ENTRY_BYTES];
    uint8_t bad[sizeof(good)];
    uint32_t n = 0u;
    stfs_ci_view_t view;
    int32_t rc;

    test_begin("test_index_reject_corrupt");
    pages_from_lengths(lens, 4u, pages);
    rc = stfs_ci_encode(pages, 4u, good, sizeof(good), &n);
    check(rc == STFS_CI_OK, "baseline encode failed");

#define EXPECT_BAD(desc, mutate) do { \
        memcpy(bad, good, n); \
        mutate; \
        rc = stfs_ci_decode(bad, n, &view); \
        check(rc == STFS_CI_ERR_BAD_INDEX, desc); \
    } while (0)

    EXPECT_BAD("bad magic accepted", bad[0] = 'X');
    EXPECT_BAD("bad version accepted", bad[4] = 2u);
    EXPECT_BAD("bad page_shift accepted", bad[5] = 13u);
    EXPECT_BAD("bad page_count accepted", bad[6] = 0u);
    EXPECT_BAD("bad stored_bytes accepted", bad[8] = (uint8_t)(bad[8] + 1u));
    EXPECT_BAD("bad reserved accepted", bad[20] = 1u);
    EXPECT_BAD("bad crc accepted", bad[16] = (uint8_t)(bad[16] ^ 1u));
    EXPECT_BAD("non-contiguous offset accepted", bad[STFS_CI_HEADER_BYTES + 4u] = 2u);
    EXPECT_BAD("zero entry length accepted", bad[STFS_CI_HEADER_BYTES + 6u] = 0u);
    EXPECT_BAD("reserved entry bit accepted", bad[STFS_CI_HEADER_BYTES + 7u] = 0x20u);
#undef EXPECT_BAD

    rc = stfs_ci_decode(good, STFS_CI_HEADER_BYTES - 1u, &view);
    check(rc == STFS_CI_ERR_BAD_INDEX, "truncated header accepted");
    rc = stfs_ci_decode(good, n - 1u, &view);
    check(rc == STFS_CI_ERR_BAD_INDEX, "truncated entries accepted");
    rc = stfs_ci_decode(NULL, n, &view);
    check(rc == STFS_CI_ERR_BAD_INDEX, "NULL index accepted");
    rc = stfs_ci_decode(good, n, NULL);
    check(rc == STFS_CI_ERR_BAD_ARG, "NULL view accepted");
}

static void test_index_locate(void)
{
    static const uint32_t lens[4] = {3000u, 3000u, 3000u, 2000u};
    stfs_ci_page_t pages[4];
    uint8_t blob[STFS_CI_HEADER_BYTES + 4u * STFS_CI_ENTRY_BYTES];
    uint32_t n = 0u;
    stfs_ci_view_t view;
    stfs_ci_chunk_t chunk;
    uint32_t p;
    int32_t rc;

    test_begin("test_index_locate");
    pages_from_lengths(lens, 4u, pages);
    for (p = 0u; p < 4u; p++) {
        pages[p].raw = 0u;
    }
    rc = stfs_ci_encode(pages, 4u, blob, sizeof(blob), &n);
    check(rc == STFS_CI_OK, "encode failed");
    rc = stfs_ci_decode(blob, n, &view);
    check(rc == STFS_CI_OK, "decode failed");
    chunk.first_cluster = 100u;
    chunk.stored_base = 0u;
    chunk.stored_clusters = (view.stored_bytes + 4087u) / 4088u;
    check(chunk.stored_clusters == 3u, "test chunk should occupy 3 clusters");

    for (p = 0u; p < 4u; p++) {
        stfs_ci_read_t r;
        uint32_t eoff, elen, eraw;
        rc = stfs_ci_locate(&view, &chunk, (uint64_t)p * 4096u, 4096u, 4088u, &r);
        check(rc == STFS_CI_OK, "locate page failed");
        check(r.page_first == p && r.page_count == 1u, "locate page range wrong");
        rc = stfs_ci_page(&view, p, &eoff, &elen, &eraw);
        check(rc == STFS_CI_OK, "page lookup failed");
        check(r.stored_off == eoff && r.stored_len == elen, "locate stored range wrong");
        check(r.first_cluster == chunk.first_cluster + eoff / 4088u, "locate first cluster wrong");
        check(r.cluster_count == ((eoff + elen - 1u) / 4088u - eoff / 4088u + 1u), "locate cluster count wrong");
    }
    {
        stfs_ci_read_t r;
        rc = stfs_ci_locate(&view, &chunk, 0u, 4u * 4096u, 4088u, &r);
        check(rc == STFS_CI_OK && r.cluster_count == chunk.stored_clusters, "whole chunk locate should cover all clusters");
    }
    {
        stfs_ci_read_t r;
        rc = stfs_ci_locate(&view, &chunk, 4u * 4096u, 1u, 4088u, &r);
        check(rc == STFS_CI_ERR_OUT_OF_RANGE, "out-of-range locate accepted");
        rc = stfs_ci_locate(&view, &chunk, 0u, 0u, 4088u, &r);
        check(rc == STFS_CI_ERR_BAD_ARG, "zero read_len accepted");
        chunk.stored_clusters = 0u;
        rc = stfs_ci_locate(&view, &chunk, 0u, 1u, 4088u, &r);
        check(rc == STFS_CI_ERR_BAD_ARG, "zero stored_clusters accepted");
    }
}

static void test_index_read_amp(void)
{
    static const uint32_t lens[4] = {3000u, 3000u, 3000u, 2000u};
    stfs_ci_page_t pages[4];
    uint8_t blob[STFS_CI_HEADER_BYTES + 4u * STFS_CI_ENTRY_BYTES];
    uint32_t n = 0u;
    stfs_ci_view_t view;
    stfs_ci_chunk_t chunk;
    uint32_t p;
    int32_t rc;

    test_begin("test_index_read_amp");
    pages_from_lengths(lens, 4u, pages);
    for (p = 0u; p < 4u; p++) {
        pages[p].raw = 0u;
    }
    rc = stfs_ci_encode(pages, 4u, blob, sizeof(blob), &n);
    check(rc == STFS_CI_OK, "encode failed");
    rc = stfs_ci_decode(blob, n, &view);
    check(rc == STFS_CI_OK, "decode failed");
    chunk.first_cluster = 7u;
    chunk.stored_base = 0u;
    chunk.stored_clusters = (view.stored_bytes + 4087u) / 4088u;
    check(chunk.stored_clusters == 3u, "amp test chunk should be 3 clusters");
    for (p = 0u; p < 4u; p++) {
        stfs_ci_read_t r;
        rc = stfs_ci_locate(&view, &chunk, (uint64_t)p * 4096u, 4096u, 4088u, &r);
        check(rc == STFS_CI_OK, "locate failed");
        check(r.cluster_count <= 2u, "aligned 4 KiB read must touch <=2 clusters");
    }
}


static void test_index_padding(void)
{
    static const uint32_t lens[4] = {3000u, 3000u, 3000u, 2000u};
    static const uint32_t offs[4] = {0u, 3000u, 6100u, 9200u};
    stfs_ci_page_t pages[4];
    uint8_t blob[STFS_CI_HEADER_BYTES + 4u * STFS_CI_ENTRY_BYTES];
    uint32_t n = 0u;
    stfs_ci_view_t view;
    stfs_ci_chunk_t chunk;
    stfs_ci_read_t rd;
    int32_t rc;
    uint32_t p;

    test_begin("test_index_padding");
    for (p = 0u; p < 4u; p++) {
        pages[p].off = offs[p];
        pages[p].length = lens[p];
        pages[p].raw = 0u;
    }
    rc = stfs_ci_encode(pages, 4u, blob, sizeof(blob), &n);
    check(rc == STFS_CI_OK, "encode with gaps failed");
    rc = stfs_ci_decode(blob, n, &view);
    check(rc == STFS_CI_OK, "decode with gaps failed");
    check(view.stored_bytes == 11200u, "stored_bytes with gaps wrong");
    for (p = 0u; p < 4u; p++) {
        uint32_t eoff, elen, eraw;
        rc = stfs_ci_page(&view, p, &eoff, &elen, &eraw);
        check(rc == STFS_CI_OK && eoff == offs[p] && elen == lens[p], "gap page entry wrong");
    }
    chunk.first_cluster = 10u;
    chunk.stored_base = 100u;
    chunk.stored_clusters = 3u;
    rc = stfs_ci_locate(&view, &chunk, 2u * 4096u, 4096u, 4088u, &rd);
    check(rc == STFS_CI_OK, "locate with base failed");
    check(rd.stored_off == 6100u && rd.cluster_count <= 2u, "locate with base/padding wrong");
    check(rd.first_cluster == 11u, "base byte offset cluster wrong");
}
int main(void)
{
    test_index_roundtrip();
    test_index_variable_pages();
    test_index_reject_corrupt();
    test_index_locate();
    test_index_read_amp();
    test_index_padding();
    printf("SUMMARY checks=%d failed=%d\n", g_checks, g_fail_total);
    return (g_fail_total == 0) ? 0 : 1;
}