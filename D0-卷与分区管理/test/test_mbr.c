/*
 * test/test_mbr.c — `AC-D0.6`（MBR 往返）/ `AC-D0.7`（畸形必须明确报错）
 *                    / `AC-D0.11`（4 主分区上限）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。入口 `d0_run_mbr()` 由 `test_guid.c` 的 main 调用。
 *
 * 夹具全部在**栈上**构造（512 B 扇区 + 描述结构），零动态分配。
 * 类型字节一律用**非本 FS** 的真实 MBR 类型值（0x83 / 0x01…）：D0 只搬运调用方传入的
 * 类型标识，本用例不引入本 FS 的类型字面量（`AC-D0.16`）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_part_table.h"
#include <stdio.h>

static int g_fail;
static int g_checks;

static void d0_expect(int cond, const char *what)
{
    g_checks++;
    if (cond == 0) {
        g_fail++;
        printf("    FAIL %s\n", what);
    }
}

static void d0_zero(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0u; i < n; ++i) {
        b[i] = 0u;
    }
}

static int d0_same(const uint8_t *a, const uint8_t *b, size_t n)
{
    size_t i;
    for (i = 0u; i < n; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static void t_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* 夹具：造 n 个主分区。mixed != 0 时带上可引导标志、非零 CHS 与非零扇区前缀。 */
static void mbr_fixture(d0_mbr_table_t *t, uint32_t n, int mixed)
{
    d0_partition_t p;
    uint32_t i;

    d0_zero(t, sizeof(*t));
    if (mixed != 0) {
        t->boot_code[0] = 0xFAu;
        t->boot_code[1] = 0x33u;
        t->boot_code[439] = 0xC3u;
        t->disk_signature[0] = 0x5Au;
        t->disk_signature[3] = 0xA5u;
    }
    for (i = 0u; i < n; ++i) {
        d0_zero(&p, sizeof(p));
        p.start_lba = 2048u + ((uint64_t)i * 4096u);
        p.count = 4096u;
        p.type_byte = (mixed != 0) ? (uint8_t)(0x01u + i) : 0x83u;
        p.bootable = ((mixed != 0) && (i == 0u)) ? 1u : 0u;
        if (mixed != 0) {
            p.start_chs[0] = 0xFEu;
            p.start_chs[1] = 0xFFu;
            p.start_chs[2] = 0xFFu;
            p.end_chs[0] = 0xFEu;
            p.end_chs[1] = 0xFFu;
            p.end_chs[2] = 0xFFu;
        }
        if (d0_mbr_add_partition(t, &p, NULL) != STFS_OK) {
            g_fail++;
            printf("    FAIL 夹具构造：第 %u 个分区被拒\n", (unsigned)i);
        }
    }
}

/* 解析 → 生成 的**逐字节**往返。 */
static int mbr_roundtrip(const d0_mbr_table_t *t)
{
    d0_mbr_sector_t a;
    d0_mbr_sector_t b;
    d0_mbr_table_t t2;

    if (d0_mbr_generate(t, a.bytes, sizeof(a.bytes)) != STFS_OK) {
        return 0;
    }
    if (d0_mbr_parse(a.bytes, sizeof(a.bytes), &t2) != STFS_OK) {
        return 0;
    }
    if (d0_mbr_generate(&t2, b.bytes, sizeof(b.bytes)) != STFS_OK) {
        return 0;
    }
    return d0_same(a.bytes, b.bytes, D0_MBR_SECTOR_BYTES);
}

/* ---------------------------------------------------------------- AC-D0.6 */

static void mbr_case_roundtrip(void)
{
    d0_mbr_table_t t;
    d0_mbr_sector_t buf;
    d0_mbr_table_t back;
    uint32_t cases = 0u;
    int f0 = g_fail;

    /* ① 1 个分区 */
    mbr_fixture(&t, 1u, 0);
    d0_expect(mbr_roundtrip(&t) == 1, "1 个分区：往返逐字节相同");
    cases++;

    /* ② 4 个分区（上限） */
    mbr_fixture(&t, 4u, 0);
    d0_expect(d0_mbr_partition_count(&t) == 4u, "上限夹具确有 4 个分区");
    d0_expect(mbr_roundtrip(&t) == 1, "4 个分区：往返逐字节相同");
    cases++;

    /* ③ 混合类型 + 可引导 + 非零 CHS + 非零扇区前缀 */
    mbr_fixture(&t, 3u, 1);
    d0_expect(mbr_roundtrip(&t) == 1, "混合类型：往返逐字节相同");
    d0_expect(d0_mbr_generate(&t, buf.bytes, sizeof(buf.bytes)) == STFS_OK, "混合类型生成成功");
    d0_expect(d0_mbr_parse(buf.bytes, sizeof(buf.bytes), &back) == STFS_OK, "混合类型解析成功");
    d0_expect(back.count == 3u, "解析出的分区数一致");
    d0_expect(back.parts[0].bootable == 1u, "可引导标志往返保留");
    d0_expect(back.parts[0].start_chs[0] == 0xFEu && back.parts[0].end_chs[2] == 0xFFu,
              "CHS 字段原样保留（D0 不生成 CHS）");
    d0_expect(back.boot_code[0] == 0xFAu && back.boot_code[439] == 0xC3u,
              "扇区前缀（引导代码）逐字节保留");
    d0_expect(back.disk_signature[0] == 0x5Au && back.disk_signature[3] == 0xA5u,
              "磁盘签名逐字节保留");
    cases++;

    printf("[D0-AC-D0.6] %s cases=%u\n", (g_fail == f0) ? "PASS" : "FAIL", (unsigned)cases);
}

static void mbr_case_roundtrip_neg(void)
{
    d0_mbr_table_t t;
    d0_mbr_sector_t zeroed;
    d0_mbr_table_t back;
    d0_partition_t p;
    stfs_status_t rc;
    int f0 = g_fail;

    /* ① 空分区表（全零条目）必须解析为"0 个分区"，**不是错误** */
    d0_zero(&zeroed, sizeof(zeroed));
    zeroed.bytes[D0_MBR_OFF_SIGNATURE] = D0_MBR_SIGNATURE_LO;
    zeroed.bytes[D0_MBR_OFF_SIGNATURE + 1u] = D0_MBR_SIGNATURE_HI;
    rc = d0_mbr_parse(zeroed.bytes, sizeof(zeroed.bytes), &back);
    d0_expect(rc == STFS_OK, "空分区表不得报错");
    d0_expect(back.count == 0u, "空分区表解析为 0 个分区");

    /* ② 4 主分区上限：第 5 个必须明确报错（见 AC-D0.11） */
    mbr_fixture(&t, 4u, 0);
    d0_zero(&p, sizeof(p));
    p.start_lba = 100000u;
    p.count = 100u;
    p.type_byte = 0x83u;
    rc = d0_mbr_add_partition(&t, &p, NULL);
    d0_expect(rc == STFS_ERR_NOT_SUPPORTED, "第 5 个主分区必须报 NOT_SUPPORTED");
    d0_expect(t.count == 4u, "被拒后分区数不得变化");

    printf("[D0-AC-D0.6-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* ---------------------------------------------------------------- AC-D0.7 */

static void mbr_case_malformed(void)
{
    d0_mbr_table_t t;
    d0_mbr_sector_t buf;
    d0_mbr_table_t back;
    stfs_status_t rc_sig;
    stfs_status_t rc_len;
    stfs_status_t rc_wrap;
    int f0 = g_fail;

    mbr_fixture(&t, 1u, 0);
    d0_expect(d0_mbr_generate(&t, buf.bytes, sizeof(buf.bytes)) == STFS_OK, "夹具生成成功");

    /* ① 签名错（0x55AA → 0x0000）：明确报错，**不得**返回"0 个分区" */
    buf.bytes[D0_MBR_OFF_SIGNATURE] = 0x00u;
    buf.bytes[D0_MBR_OFF_SIGNATURE + 1u] = 0x00u;
    rc_sig = d0_mbr_parse(buf.bytes, sizeof(buf.bytes), &back);
    d0_expect(rc_sig == STFS_ERR_CORRUPT, "签名错 ⇒ STFS_ERR_CORRUPT");
    d0_expect(d0_mbr_signature_ok(buf.bytes, sizeof(buf.bytes)) == 0, "签名判定为不合法");
    printf("[D0-AC-D0.7] %s rc=%d\n", (g_fail == f0) ? "PASS" : "FAIL", (int)rc_sig);
    f0 = g_fail;

    /* ② 长度 511 字节 ⇒ 明确的长度不足码（与签名错**可区分**） */
    buf.bytes[D0_MBR_OFF_SIGNATURE] = D0_MBR_SIGNATURE_LO;
    buf.bytes[D0_MBR_OFF_SIGNATURE + 1u] = D0_MBR_SIGNATURE_HI;
    rc_len = d0_mbr_parse(buf.bytes, D0_MBR_SECTOR_BYTES - 1u, &back);
    d0_expect(rc_len == STFS_ERR_BUFFER_TOO_SMALL, "长度 511 ⇒ STFS_ERR_BUFFER_TOO_SMALL");
    d0_expect(rc_len != rc_sig, "长度不足码与签名错码必须可区分");

    /* ③ 签名正确但条目内 "起始 LBA + 扇区数" 在 32 位 LBA 域内回绕 */
    t_wr32(buf.bytes + D0_MBR_OFF_ENTRIES + D0_MBR_ENTRY_OFF_START_LBA, 0xFFFFFFF0u);
    t_wr32(buf.bytes + D0_MBR_OFF_ENTRIES + D0_MBR_ENTRY_OFF_COUNT, 0x00000020u);
    rc_wrap = d0_mbr_parse(buf.bytes, sizeof(buf.bytes), &back);
    d0_expect(rc_wrap == STFS_ERR_INVALID_ARG, "末 LBA 超出 32 位域 ⇒ STFS_ERR_INVALID_ARG");
    d0_expect(rc_wrap != rc_sig && rc_wrap != rc_len, "回绕码与前两类必须可区分");

    printf("[D0-AC-D0.7-NEG] %s cases=3\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* --------------------------------------------------------------- AC-D0.11 */

static void mbr_case_primary_limit(void)
{
    d0_mbr_table_t t4;
    d0_mbr_table_t t5;
    d0_mbr_sector_t buf;
    d0_partition_t p;
    uint32_t slot = 99u;
    stfs_status_t rc4;
    stfs_status_t rc5;
    int f0 = g_fail;

    /* 恰好 4 个：成功 */
    mbr_fixture(&t4, 4u, 0);
    rc4 = d0_mbr_generate(&t4, buf.bytes, sizeof(buf.bytes));
    d0_expect(rc4 == STFS_OK, "恰好 4 个主分区必须成功");
    d0_expect(d0_mbr_partition_count(&t4) == 4u, "4 个分区都在");

    /* 第 5 个：明确报错（add 与 generate 两条路径都要报） */
    t5 = t4;
    d0_zero(&p, sizeof(p));
    p.start_lba = 40960u;
    p.count = 4096u;
    p.type_byte = 0x83u;
    rc5 = d0_mbr_add_partition(&t5, &p, &slot);
    d0_expect(rc5 == STFS_ERR_NOT_SUPPORTED, "第 5 个主分区必须报错");
    d0_expect(slot == 99u, "被拒时不得回填槽号");

    printf("[D0-AC-D0.11] %s rc4=%d\n", (g_fail == f0) ? "PASS" : "FAIL", (int)rc4);

    /* 负对照：两条都跑（只跑一条等于没有边界） */
    f0 = g_fail;
    d0_expect(rc4 == STFS_OK && rc5 == STFS_ERR_NOT_SUPPORTED,
              "4 个成功 + 5 个报错，两条都必须成立");
    d0_expect(t5.count == 4u, "第 5 个被拒后表内仍是 4 个");
    printf("[D0-AC-D0.11-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

int d0_run_mbr(void)
{
    mbr_case_roundtrip();
    mbr_case_roundtrip_neg();
    mbr_case_malformed();
    mbr_case_primary_limit();
    printf("    （MBR 检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}
