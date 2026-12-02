/*
 * test/test_types.c — `AC-D0.16`：分区类型标识**一律作为入参**，本包不内嵌字面量
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。
 *
 * 判据分两半：
 *   · **本文件**：接口签名的编译期检查 + "类型标识只被搬运"的运行期检查；
 *   · **build.py**：D0 非测试源码里 `0x7F` / 本 FS GUID 字面量命中数必须为 0
 *     （带合成样本的负对照，见 `[D0-AC-D0.16]` / `[D0-AC-D0.16-NEG]`）。
 *
 * 取向裁定前的正确形态：MBR 类型字节与 GPT 类型 GUID 的**权威值**在
 * `10-公共约定.md` §3 与 `stfs.h`（`STFS_MBR_TYPE_BYTE` / `STFS_GPT_TYPE_GUID`）；
 * 裁定后**只改那一处**，`D0` 源码零改动。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_part_table.h"
#include "d0_guid.h"
#include "stfs.h"
#include <stdio.h>

/*
 * 编译期：D0 **不得**定义自己的分区类型标识常量。
 * （值的单一事实源是 stfs.h；D0 只接收入参。）
 */
#if defined(D0_MBR_TYPE_BYTE) || defined(D0_GPT_TYPE_GUID) || defined(D0_PART_TYPE)
#  error "D0 不得内嵌分区类型标识常量：类型字节/GUID 必须是调用方入参（AC-D0.16）"
#endif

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

static int d0_hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* 把 stfs.h 的 GUID 字符串（单一事实源）解析成 16 字节显示序（测试侧独立复算）。 */
static int d0_parse_guid_string(const char *s, uint8_t out[16])
{
    uint32_t n = 0u;
    int hi = -1;
    while (*s != '\0') {
        int v;
        if (*s == '-') {
            s++;
            continue;
        }
        v = d0_hexval(*s);
        if (v < 0) {
            return 0;
        }
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= 16u) {
                return 0;
            }
            out[n] = (uint8_t)(((uint32_t)hi << 4) | (uint32_t)v);
            n++;
            hi = -1;
        }
        s++;
    }
    return (n == 16u) ? 1 : 0;
}

int d0_run_types(void)
{
    d0_mbr_table_t mt;
    d0_mbr_sector_t mbr_buf;
    d0_gpt_table_t gt;
    d0_gpt_geom_t geom;
    d0_partition_t p;
    uint8_t type_display[16];
    uint8_t type_disk[16];
    uint32_t j;
    int f0 = g_fail;

    /* 接口签名（编译期固化；这里只做"它确实存在且可赋值"的运行期证据） */
    stfs_status_t (*volatile f_add)(d0_mbr_table_t *, const d0_partition_t *,
                                    uint32_t *) = d0_mbr_add_partition;
    stfs_status_t (*volatile f_mbrgen)(const d0_mbr_table_t *, uint8_t *,
                                       size_t) = d0_mbr_generate;
    stfs_status_t (*volatile f_gptgen)(const d0_partition_t *, uint32_t,
                                       const d0_gpt_geom_t *,
                                       d0_gpt_table_t *) = d0_gpt_generate;

    d0_zero(&mt, sizeof(mt));
    d0_zero(&geom, sizeof(geom));
    d0_zero(&p, sizeof(p));
    d0_zero(type_display, sizeof(type_display));

    d0_expect(f_add != NULL && f_mbrgen != NULL && f_gptgen != NULL,
              "公开接口存在：类型标识由调用方经描述结构体传入");

    /* 类型字节取自 stfs.h 的单一事实源，由**调用方**传进 D0 */
    p.type_byte = (uint8_t)STFS_MBR_TYPE_BYTE;
    p.start_lba = 2048u;
    p.count = 2048u;
    d0_expect(d0_mbr_add_partition(&mt, &p, NULL) == STFS_OK, "入参类型字节被接受");
    d0_expect(d0_mbr_generate(&mt, mbr_buf.bytes, sizeof(mbr_buf.bytes)) == STFS_OK,
              "MBR 生成成功");
    d0_expect(mbr_buf.bytes[D0_MBR_OFF_ENTRIES + D0_MBR_ENTRY_OFF_TYPE] ==
              (uint8_t)STFS_MBR_TYPE_BYTE,
              "类型字节原样落到盘上（D0 只搬运，不解释）");

    /* GPT 类型 GUID 同样来自单一事实源（显示序） */
    d0_expect(d0_parse_guid_string(STFS_GPT_TYPE_GUID, type_display) == 1,
              "STFS_GPT_TYPE_GUID 可解析为 16 字节显示序");
    for (j = 0u; j < 16u; ++j) {
        p.type_guid[j] = type_display[j];
        p.unique_guid[j] = (uint8_t)(0x90u + j);
    }
    geom.total_lbas = 262144u;
    d0_expect(d0_gpt_generate(&p, 1u, &geom, &gt) == STFS_OK, "GPT 生成成功");
    d0_guid_display_to_disk(type_display, type_disk);
    d0_expect(d0_same(gt.entries[0].bytes, type_disk, 16u) == 1,
              "类型 GUID 原样搬运（经唯一端序转换点）");
    d0_expect(gt.entries[0].bytes[D0_GPT_ENTRY_OFF_TYPE_GUID] == type_disk[0],
              "条目首字节即类型 GUID 的盘上首字节");

    printf("[D0-AC-D0.16] %s sig=ok literals=0（字面量扫描见 build.py）\n",
           (g_fail == f0) ? "PASS" : "FAIL");
    printf("    （类型标识检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}
