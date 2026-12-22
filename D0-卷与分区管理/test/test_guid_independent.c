/*
 * test/test_guid_independent.c — `AC-D0.3` / `AC-D0.4`：**独立读取器**
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。
 *
 * 本文件的意义（`10-公共约定` §16.5 的机器判据 ②③）：
 *   · 独立读取器是**本文件内的静态函数**，只按 UEFI 规范的手写偏移读字节；
 *   · 它**不调用**任何 `d0_guid_*` 入口（`build.py` 有源码扫描钉住这一点），
 *     故"D0 自己算错自己验过"不可能成立；
 *   · 它读的是**原始 16 字节**（不做任何端序解释）——盘上写成什么，它就读出什么。
 *     正因为如此，"写错端序"才会表现为**字节不同**（`AC-D0.3-NEG` / `AC-D0.4`）。
 *
 * 两串期望字节取自 `10-公共约定.md` §3（分区标识表）+ §16.5（GUID 字节序契约）；
 * 夹具内出现受限字面量是 `AC-D0.16` 明文允许的例外（已按 §3 标注来源）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_part_table.h"   /* GPT 生成（会传递引入 d0_guid.h 的声明，但本文件不调用其入口） */
#include <stdio.h>

/* 显示序 / 盘上序：来自 `10-公共约定.md` §3 与 §16.5（夹具例外，见 AC-D0.16） */
static const uint8_t IND_DISPLAY[D0_GUID_BYTES] = {
    0x13u, 0x07u, 0x3cu, 0x46u, 0xc0u, 0xdau, 0x46u, 0x96u,
    0x81u, 0x7fu, 0x6du, 0x12u, 0x90u, 0x25u, 0x15u, 0xe3u
};
static const uint8_t IND_ONDISK[D0_GUID_BYTES] = {
    0x46u, 0x3cu, 0x07u, 0x13u, 0xdau, 0xc0u, 0x96u, 0x46u,
    0x81u, 0x7fu, 0x6du, 0x12u, 0x90u, 0x25u, 0x15u, 0xe3u
};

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

static int d0_same(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static int d0_diff(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    return (d0_same(a, b, n) == 0) ? 1 : 0;
}

static void d0_zero(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0u; i < n; ++i) {
        b[i] = 0u;
    }
}

/* ---- 独立读取器（本文件静态函数：只用偏移与原始字节） -------------------
 *
 * GPT 条目按 UEFI 规范：偏移 0 起 16 字节 = PartitionTypeGUID（EFI_GUID 混合端序）。
 * 这里**刻意不做端序解释**：读出的就是盘上那 16 个字节。
 */
static void ind_read_type_guid_raw(const uint8_t *entry, uint8_t out[D0_GUID_BYTES])
{
    uint32_t i;
    for (i = 0u; i < D0_GUID_BYTES; ++i) {
        out[i] = entry[i];
    }
}

/* 独立读取器：起始 / 末尾 LBA（UEFI 规范偏移 32 / 40，小端）。 */
static uint64_t ind_rd64(const uint8_t *p)
{
    uint64_t v = 0u;
    uint32_t i;
    for (i = 0u; i < 8u; ++i) {
        v |= ((uint64_t)p[i]) << (8u * i);
    }
    return v;
}

static void ind_case(uint8_t *out_raw, uint64_t *out_start, uint64_t *out_last,
                     const d0_gpt_table_t *tbl)
{
    ind_read_type_guid_raw(tbl->entries[0].bytes, out_raw);
    *out_start = ind_rd64(tbl->entries[0].bytes + 32u);
    *out_last = ind_rd64(tbl->entries[0].bytes + 40u);
}

static void ind_hex(const uint8_t *b, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        printf("%02x", (unsigned)b[i]);
    }
}

int d0_run_guid_independent(void)
{
    d0_partition_t in;
    d0_gpt_geom_t geom;
    d0_gpt_table_t tbl;
    uint8_t raw[D0_GUID_BYTES];
    uint8_t raw_wrong[D0_GUID_BYTES];
    uint8_t wrong_entry[D0_GPT_ENTRY_BYTES];
    uint64_t start = 0u, last = 0u;
    uint32_t i;
    int f0;

    d0_zero(&in, sizeof(in));
    d0_zero(&geom, sizeof(geom));
    in.start_lba = 2048u;
    in.count = 4096u;
    for (i = 0u; i < D0_GUID_BYTES; ++i) {
        in.type_guid[i] = IND_DISPLAY[i];       /* 调用方给的是**显示序** */
        in.unique_guid[i] = (uint8_t)(0xC0u + i);
    }
    geom.total_lbas = 262144u;                  /* 128 MiB 镜像 */

    /* ---------------- AC-D0.3：独立读取器 == 事实源的盘上序 ---------------- */
    f0 = g_fail;
    d0_expect(d0_gpt_generate(&in, 1u, &geom, &tbl) == STFS_OK, "GPT 生成成功");
    ind_case(raw, &start, &last, &tbl);
    for (i = 0u; i < D0_GUID_BYTES; ++i) {
        d0_expect(raw[i] == IND_ONDISK[i],
                  "独立读取器读出的 16 字节 == 显示序经规范转换后的盘上序");
    }
    d0_expect(start == 2048u && last == 2048u + 4096u - 1u,
              "独立读取器读出的起止 LBA 与输入描述一致");
    printf("[D0-AC-D0.3] %s guid=", (g_fail == f0) ? "PASS" : "FAIL");
    ind_hex(raw, D0_GUID_BYTES);
    printf("\n");

    /* ------- AC-D0.3-NEG：与"显示序直写"的字节序列必须不同（抓原样直传） ------- */
    f0 = g_fail;
    for (i = 0u; i < D0_GPT_ENTRY_BYTES; ++i) {
        wrong_entry[i] = tbl.entries[0].bytes[i];
    }
    for (i = 0u; i < D0_GUID_BYTES; ++i) {
        wrong_entry[i] = IND_DISPLAY[i];        /* 错误做法：按显示序直写 */
    }
    ind_read_type_guid_raw(wrong_entry, raw_wrong);
    d0_expect(d0_diff(raw_wrong, IND_ONDISK, D0_GUID_BYTES) == 1,
              "直写显示序 ⇒ 独立读取器读到的字节必须与盘上序**不同**");
    d0_expect(d0_diff(raw_wrong, raw, D0_GUID_BYTES) == 1,
              "直写显示序 ⇒ 与正确路径的字节序列也必须不同");
    printf("[D0-AC-D0.3-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");

    /* ------------- AC-D0.4：变异用例（--mutate-guid-identity 下必须红） -------------
     *
     * ① 正确路径：D0 写下的 16 字节必须就是盘上序 —— 把 d0_guid.c 的转换改成
     *    恒等映射后，这一条必红（`build.py --mutate-guid-identity` 会断言它红）。
     * ② 故意直写显示序 ⇒ 必须与单一事实源**不同**（mismatch=1）：证明本用例
     *    不是"自说自话"（若两者总相同，说明读取器与事实源同源）。
     */
    f0 = g_fail;
    {
        int mismatch = 0;
        ind_read_type_guid_raw(tbl.entries[0].bytes, raw);
        d0_expect(d0_same(raw, IND_ONDISK, D0_GUID_BYTES) == 1,
                  "正确路径必须给出盘上序（恒等变异下必红）");
        if (d0_diff(raw_wrong, IND_ONDISK, D0_GUID_BYTES) == 1) {
            mismatch = 1;
        }
        d0_expect(mismatch == 1, "故意直写显示序必须报出差异（mismatch 必须为 1）");
        printf("[D0-AC-D0.4] %s mismatch=%d\n",
               (g_fail == f0) ? "PASS" : "FAIL", mismatch);
    }

    printf("    （guid 独立读取器检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}
