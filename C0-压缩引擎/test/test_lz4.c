/*
 * test_lz4.c — 压缩引擎独立测试（含变异自证；宿主可执行，非驱动）
 * ============================================================================
 * 四组用例：
 *   test_roundtrip_shapes  多种形状/尺寸 roundtrip（空、短于 13、随机、重复、跨 64K 等）
 *   test_ratio_live        可压缩数据确实被压小（抓「只发字面量」变异）
 *   test_bounds_and_args   参数/工作区/缓冲界；错误不越界写（canary）
 *   test_reject_malformed  截断/零 offset/越界 offset/末块规则逐条拒
 * 失败输出 `FAIL <test_name>: ...`，退出码 1；变异变体必须出现指定 FAIL。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "lz4_block_internal.h"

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

static uint32_t prng_next(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void fill_pattern(uint8_t *buf, uint32_t n, int kind, uint32_t seed)
{
    static const char *phrase = "StFS compression probe 0123456789 abcdefghijklmnopqrstuvwxyz ";
    uint32_t plen = (uint32_t)strlen(phrase);
    uint32_t state = seed;
    uint32_t i;

    for (i = 0u; i < n; i++) {
        switch (kind) {
        case 0: buf[i] = (uint8_t)prng_next(&state); break;
        case 1: buf[i] = (uint8_t)phrase[i % plen]; break;
        case 2: buf[i] = 0u; break;
        case 3: buf[i] = (uint8_t)((i / 37u) & 0xFFu); break;
        case 4: buf[i] = (uint8_t)((i % 13u) * 17u + (i / 13u) % 7u); break;
        default: buf[i] = 0x5Au; break;
        }
    }
}

static int roundtrip_one(const uint8_t *src, uint32_t n, const char *label)
{
    uint32_t bound = stfs_lz4_compress_bound(n);
    uint8_t *comp = (uint8_t *)malloc(bound + 16u);
    uint8_t *out = (uint8_t *)malloc(n + 16u);
    void *ws = malloc(STFS_LZ4_WORKSPACE_BYTES + 16u);
    uint32_t clen = 0u, dlen = 0u;
    int32_t rc, rc2;
    char msg[256];

    if (!comp || !out || !ws) {
        printf("FAIL %s: malloc failed (%s)\n", g_test_name, label);
        g_fail_total++;
        free(comp); free(out); free(ws);
        return 0;
    }
    memset(comp, 0xCC, bound + 16u);
    rc = stfs_lz4_compress(n ? src : NULL, n, comp, bound, ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
    snprintf(msg, sizeof(msg), "%s: compress rc=%d n=%u", label, (int)rc, n);
    check(rc == STFS_LZ4_OK, msg);
    if (rc == STFS_LZ4_OK) {
        snprintf(msg, sizeof(msg), "%s: compressed len %u > bound %u", label, clen, bound);
        check(clen <= bound && clen >= 1u, msg);
        snprintf(msg, sizeof(msg), "%s: compressed overruns bound", label);
        check(comp[bound] == 0xCCu, msg);
        memset(out, 0xDD, n + 16u);
        rc2 = stfs_lz4_decompress(comp, clen, out, n, &dlen);
        snprintf(msg, sizeof(msg), "%s: decompress rc=%d (clen=%u)", label, (int)rc2, clen);
        check(rc2 == STFS_LZ4_OK, msg);
        snprintf(msg, sizeof(msg), "%s: decompressed len %u != %u", label, dlen, n);
        check(rc2 == STFS_LZ4_OK && dlen == n, msg);
        snprintf(msg, sizeof(msg), "%s: roundtrip bytes differ", label);
        check(rc2 == STFS_LZ4_OK && (n == 0u || memcmp(out, src, n) == 0), msg);
        snprintf(msg, sizeof(msg), "%s: decompress overruns dst_cap", label);
        check(out[n] == 0xDDu, msg);
    }
    free(comp); free(out); free(ws);
    return rc == STFS_LZ4_OK;
}

static void test_roundtrip_shapes(void)
{
    static const uint32_t sizes[] = {
        0u, 1u, 2u, 3u, 4u, 5u, 6u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 31u,
        64u, 255u, 256u, 257u, 1024u, 4072u, 4096u, 8192u, 65535u, 65536u, 100000u
    };
    size_t si; int kind;
    uint8_t *src = (uint8_t *)malloc(100000u);
    char label[96];

    test_begin("test_roundtrip_shapes");
    if (!src) { check(0, "malloc failed"); return; }
    for (si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
        for (kind = 0; kind <= 4; kind++) {
            uint32_t n = sizes[si];
            fill_pattern(src, n, kind, 0x12345678u + (uint32_t)kind * 977u + n);
            snprintf(label, sizeof(label), "kind=%d size=%u", kind, n);
            if (!roundtrip_one(src, n, label)) {
                /* 已记录失败，继续跑完其余形状 */
            }
        }
    }
    /* 长程重复（>64 KiB 偏移上限之外，前面部分仍可匹配） */
    {
        uint32_t n = 100000u;
        uint32_t i;
        for (i = 0u; i < n; i++) src[i] = (uint8_t)((i % 251u == 0u) ? (i / 251u) : 0x41u);
        roundtrip_one(src, n, "long-range 100000");
    }
    free(src);
}

static void test_ratio_live(void)
{
    uint32_t n = 65536u;
    uint8_t *src = (uint8_t *)malloc(n);
    uint32_t bound = stfs_lz4_compress_bound(n);
    uint8_t *comp = (uint8_t *)malloc(bound);
    void *ws = malloc(STFS_LZ4_WORKSPACE_BYTES + 16u);
    uint32_t clen = 0u;
    int32_t rc;
    char msg[160];

    test_begin("test_ratio_live");
    if (!src || !comp || !ws) { check(0, "malloc failed"); free(src); free(comp); free(ws); return; }
    fill_pattern(src, n, 1, 7u);
    rc = stfs_lz4_compress(src, n, comp, bound, ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
    check(rc == STFS_LZ4_OK, "compress(pettern) rc != OK");
    snprintf(msg, sizeof(msg), "compressible 64 KiB did not shrink below 1/4 (clen=%u)", clen);
    check(rc == STFS_LZ4_OK && clen < n / 4u, msg);
    fill_pattern(src, n, 0, 99u);
    rc = stfs_lz4_compress(src, n, comp, bound, ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
    check(rc == STFS_LZ4_OK, "compress(random) rc != OK");
    snprintf(msg, sizeof(msg), "random 64 KiB should not shrink below 95%% (clen=%u)", clen);
    check(rc == STFS_LZ4_OK && clen >= (n / 100u) * 95u, msg);
    free(src); free(comp); free(ws);
}

static void test_bounds_and_args(void)
{
    uint8_t src[1000];
    uint8_t dst[1200];
    uint8_t comp[1200];
    uint8_t ws[STFS_LZ4_WORKSPACE_BYTES + 8u];
    uint32_t clen = 123u, dlen = 123u;
    uint32_t bound;
    int32_t rc;

    test_begin("test_bounds_and_args");
    fill_pattern(src, sizeof(src), 1, 3u);
    bound = stfs_lz4_compress_bound((uint32_t)sizeof(src));
    check(bound >= sizeof(src) && bound < sizeof(comp), "compress_bound(1000) out of expected range");
    check(stfs_lz4_compress_bound(0u) >= 16u, "compress_bound(0) too small");
    check(stfs_lz4_compress_bound(0xFFFFFFFFu) == 0xFFFFFFFFu, "compress_bound overflow not saturated");

    rc = stfs_lz4_compress(src, sizeof(src), dst, sizeof(dst), ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
    check(rc == STFS_LZ4_OK && clen > 0u, "baseline compress failed");
    rc = stfs_lz4_compress(src, sizeof(src), dst, sizeof(dst), ws, STFS_LZ4_WORKSPACE_BYTES, NULL);
    check(rc == STFS_LZ4_ERR_BAD_ARG, "NULL out_len accepted");
    rc = stfs_lz4_compress(NULL, 10u, dst, sizeof(dst), ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
    check(rc == STFS_LZ4_ERR_BAD_ARG, "NULL src accepted");
    rc = stfs_lz4_compress(src, sizeof(src), dst, sizeof(dst), NULL, STFS_LZ4_WORKSPACE_BYTES, &clen);
    check(rc == STFS_LZ4_ERR_WORKSPACE, "NULL workspace accepted");
    rc = stfs_lz4_compress(src, sizeof(src), dst, sizeof(dst), ws, STFS_LZ4_WORKSPACE_BYTES - 1u, &clen);
    check(rc == STFS_LZ4_ERR_WORKSPACE, "small workspace accepted");
    rc = stfs_lz4_compress(src, sizeof(src), dst, sizeof(dst), ws + 1u, STFS_LZ4_WORKSPACE_BYTES, &clen);
    check(rc == STFS_LZ4_ERR_WORKSPACE, "misaligned workspace accepted");
    rc = stfs_lz4_compress(src, sizeof(src), dst, 0u, ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
    check(rc == STFS_LZ4_ERR_DST_TOO_SMALL && clen == 0u, "dst_cap=0 not rejected cleanly");

    /* 压缩输出缓冲过小：不越界写（canary 在 cap 之后）。 */
    {
        uint8_t small[8u + 16u];
        memset(small, 0xAA, sizeof(small));
        rc = stfs_lz4_compress(src, sizeof(src), small, 8u, ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
        check(rc == STFS_LZ4_ERR_DST_TOO_SMALL, "tiny dst_cap did not fail");
        check(clen == 0u, "out_len not reset on error");
        {
            uint32_t k; int ok = 1;
            for (k = 8u; k < sizeof(small); k++) if (small[k] != 0xAAu) ok = 0;
            check(ok, "compress wrote past dst_cap");
        }
    }

    /* 解压输出缓冲过小：不越界写。 */
    {
        uint8_t out[1000u + 32u];
        rc = stfs_lz4_compress(src, sizeof(src), comp, sizeof(comp), ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
        check(rc == STFS_LZ4_OK, "recompress for decompress-bounds failed");
        memset(out, 0xBB, sizeof(out));
        rc = stfs_lz4_decompress(comp, clen, out, 999u, &dlen);
        check(rc == STFS_LZ4_ERR_DST_TOO_SMALL, "small dst_cap decompress accepted");
        check(dlen == 0u, "out_len not reset on decompress error");
        {
            uint32_t k; int ok = 1;
            for (k = 999u; k < sizeof(out); k++) if (out[k] != 0xBBu) ok = 0;
            check(ok, "decompress wrote past dst_cap");
        }
    }

    /* 空输入：压缩产物 1 字节 0x00，解压得 0 字节；空压缩流被拒。 */
    {
        uint8_t one[4];
        uint8_t zero_out[4];
        rc = stfs_lz4_compress(NULL, 0u, one, sizeof(one), ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
        check(rc == STFS_LZ4_OK && clen == 1u && one[0] == 0u, "empty input encode wrong");
        rc = stfs_lz4_decompress(one, 1u, zero_out, 0u, &dlen);
        check(rc == STFS_LZ4_OK && dlen == 0u, "empty input decode wrong");
        rc = stfs_lz4_decompress(one, 0u, zero_out, sizeof(zero_out), &dlen);
        check(rc == STFS_LZ4_ERR_BAD_STREAM, "zero-length stream accepted");
        rc = stfs_lz4_decompress(NULL, 1u, zero_out, sizeof(zero_out), &dlen);
        check(rc == STFS_LZ4_ERR_BAD_ARG, "NULL decompress src accepted");
    }
}

static void expect_err(const char *label, const uint8_t *bytes, uint32_t n,
                       uint32_t cap, int32_t want)
{
    uint8_t out[512];
    uint32_t dlen = 777u;
    int32_t rc;
    char msg[200];

    memset(out, 0xEE, sizeof(out));
    rc = stfs_lz4_decompress(bytes, n, out, cap, &dlen);
    snprintf(msg, sizeof(msg), "%s: rc=%d expected=%d", label, (int)rc, (int)want);
    check(rc == want, msg);
}

static void test_reject_malformed(void)
{
    /* 合法的纯字面量流（5 B / 6 B）先确认解码器不是一味拒绝。 */
    static const uint8_t lit5[] = {0x50, 'a', 'b', 'c', 'd', 'e'};
    static const uint8_t lit6[] = {0x60, 'a', 'b', 'c', 'd', 'e', 'f'};
    /* 截断：token 说 1 字面量但后面没有字节。 */
    static const uint8_t trunc_lit[] = {0x10};
    /* 截断：字面量长度扩展读到一半。 */
    static const uint8_t trunc_litlen[] = {0xF0, 0xFF};
    /* offset=0（ASCII 'A' 后跟零 offset；畸形流）。 */
    static const uint8_t off_zero[] = {
        0x10, 'A', 0x00, 0x00, 0xA0,
        'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k'
    };
    /* offset 指向输出起点之前（op=1, offset=5）。 */
    static const uint8_t off_far[] = {
        0x10, 'A', 0x05, 0x00, 0xA0,
        'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k'
    };
    /* offset 只有 1 字节就截断。 */
    static const uint8_t trunc_offset[] = {0x10, 'A', 0x00};
    /* 以匹配结束、没有末序列字面量。 */
    static const uint8_t end_with_match[] = {
        0x50, 'a', 'b', 'c', 'd', 'e', 0x05, 0x00
    };
    /* 末序列字面量只有 1 字节（末匹配起点合法：4 <= 16-12）。 */
    static const uint8_t short_last_lit[] = {
        0x47, 'a', 'b', 'c', 'd', 0x04, 0x00, 0x10, 'x'
    };
    /* 末匹配起点太靠后（12 > 21-12）。 */
    static const uint8_t late_match[] = {
        0xC0, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l',
        0x0C, 0x00, 0x50, 'v', 'w', 'x', 'y', 'z'
    };
    /* 匹配长度超出 dst_cap。 */
    static const uint8_t match_overflow[] = {
        0x50, 'a', 'b', 'c', 'd', 'e', 0x05, 0x00
    };
    uint8_t out[64];
    uint32_t dlen = 0u;
    int32_t rc;

    test_begin("test_reject_malformed");
    rc = stfs_lz4_decompress(lit5, (uint32_t)sizeof(lit5), out, sizeof(out), &dlen);
    check(rc == STFS_LZ4_OK && dlen == 5u && memcmp(out, "abcde", 5u) == 0, "valid lit5 rejected");
    rc = stfs_lz4_decompress(lit6, (uint32_t)sizeof(lit6), out, sizeof(out), &dlen);
    check(rc == STFS_LZ4_OK && dlen == 6u && memcmp(out, "abcdef", 6u) == 0, "valid lit6 rejected");

    expect_err("truncated literal", trunc_lit, (uint32_t)sizeof(trunc_lit), sizeof(out), STFS_LZ4_ERR_BAD_STREAM);
    expect_err("truncated literal length", trunc_litlen, (uint32_t)sizeof(trunc_litlen), sizeof(out), STFS_LZ4_ERR_BAD_STREAM);
    expect_err("offset=0", off_zero, (uint32_t)sizeof(off_zero), sizeof(out), STFS_LZ4_ERR_BAD_STREAM);
    expect_err("offset>op", off_far, (uint32_t)sizeof(off_far), sizeof(out), STFS_LZ4_ERR_BAD_STREAM);
    expect_err("truncated offset", trunc_offset, (uint32_t)sizeof(trunc_offset), sizeof(out), STFS_LZ4_ERR_BAD_STREAM);
    expect_err("ends with match", end_with_match, (uint32_t)sizeof(end_with_match), sizeof(out), STFS_LZ4_ERR_BAD_STREAM);
    expect_err("last literals <5", short_last_lit, (uint32_t)sizeof(short_last_lit), sizeof(out), STFS_LZ4_ERR_BAD_STREAM);
    expect_err("last match starts too late", late_match, (uint32_t)sizeof(late_match), sizeof(out), STFS_LZ4_ERR_BAD_STREAM);
    expect_err("match exceeds dst_cap", match_overflow, (uint32_t)sizeof(match_overflow), 8u, STFS_LZ4_ERR_DST_TOO_SMALL);
}

int main(void)
{
    test_roundtrip_shapes();
    test_ratio_live();
    test_bounds_and_args();
    test_reject_malformed();
    printf("SUMMARY checks=%d failed=%d\n", g_checks, g_fail_total);
    return (g_fail_total == 0) ? 0 : 1;
}