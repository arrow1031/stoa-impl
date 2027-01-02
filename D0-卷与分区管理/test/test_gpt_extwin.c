/*
 * test/test_gpt_extwin.c —— **外部权威生成器**造的 GPT 的回归判据（2026-11-27）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。入口 `d0_run_gpt_extwin()` 由 `test_guid.c` 的 main 调用。
 *
 * 为什么要有这条：2026-11-27 发现 `d0_gpt_parse()` 的 CRC 用了 **CRC32C**，而 UEFI 规范
 * 对 GPT 结构要求的是 **IEEE CRC32**（反射 0xEDB88320）—— 结果 D0 读不了**任何真实 GPT**。
 * 这个缺陷之所以能长期存在，是因为我们所有 GPT 用例都是"自己生成、自己解析、自己验自己"：
 * 生成器和解析器用同一个错算法，互相验证当然通过。
 *
 * 本文件用一块 **Windows `Initialize-Disk` 建的真盘**的原始字节（见 `gpt_extwin_fixture.c`）
 * 做回归：主表头 CRC / 条目数组 CRC / 主备一致 / 两个分区项（MSR + Basic data）必须全部通过。
 * 判据以**规范**为准，不以我们的现状为准。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_part_table.h"

#include <stdio.h>
#include <string.h>

/* 夹具（`gpt_extwin_fixture.c`，字节原样，勿手改）。 */
extern const unsigned char g_win_gpt_primary_header[92];
extern const unsigned char g_win_gpt_primary_entries[16384];
extern const unsigned char g_win_gpt_backup_header[92];
extern const unsigned char g_win_gpt_backup_entries[16384];

static int g_ext_checks;
static int g_ext_fail;

static void ext_expect(int cond, const char *what)
{
    g_ext_checks++;
    if (cond == 0) {
        g_ext_fail++;
        printf("  FAIL %s\n", what);
    }
}

static uint32_t ext_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* 判据侧**独立**实现一份 IEEE CRC32（UEFI 规范对 GPT 结构的要求）：
 * 不调用 D0 的内部函数，也不调用包 20 的 CRC32C —— 那两个都不是这份判据的参照物，
 * 参照物是**规范**（校验向量见下）。 */
static uint32_t ext_crc32(const uint8_t *p, size_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    uint32_t k;

    for (i = 0u; i < n; ++i) {
        crc ^= (uint32_t)p[i];
        for (k = 0u; k < 8u; ++k) {
            uint32_t mask = (uint32_t)(0u - (crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/* GPT 表头字段偏移（UEFI 规范字面量；本文件刻意不引用 D0 的宏，保持独立）。 */
#define EXT_OFF_HEADER_SIZE 12u
#define EXT_OFF_HEADER_CRC  16u
#define EXT_OFF_ENTRY_COUNT 80u
#define EXT_OFF_ENTRY_SIZE  84u
#define EXT_OFF_ARRAY_CRC   88u
#define EXT_ENT_OFF_FIRST   32u
#define EXT_ENT_OFF_LAST    40u
#define EXT_ENT_OFF_TYPE    0u

int d0_run_gpt_extwin(void);

int d0_run_gpt_extwin(void)
{
    d0_gpt_table_t t;
    d0_partition_t parts[D0_MAX_PARTITIONS];   /* 容量必须 ≥ 表里的条目数（128），否则 BUFFER_TOO_SMALL */
    uint8_t hdr[92];
    uint8_t broken[92];
    uint32_t n = 0u;
    uint32_t stored_hdr_crc;
    uint32_t stored_arr_crc;
    stfs_status_t rc;
    uint32_t i;
    int f0;

    g_ext_checks = 0;
    g_ext_fail = 0;
    printf("\n---- 外部真 GPT 回归（Windows Initialize-Disk 产物）----\n");

    /* 0）判据自身的控制：IEEE CRC32 的标准校验向量（错了后面全是假红/假绿）。 */
    {
        static const uint8_t chk[9] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
        ext_expect(ext_crc32(chk, 9u) == 0xCBF43926u,
                   "判据侧 IEEE CRC32 命中国际校验值 0xCBF43926（123456789）");
    }

    /* 1）**主表头 CRC**：按规范覆盖 [0, HeaderSize)，CRC 字段视 0。 */
    memcpy(hdr, g_win_gpt_primary_header, sizeof(hdr));
    stored_hdr_crc = ext_rd32(hdr + EXT_OFF_HEADER_CRC);
    memset(hdr + EXT_OFF_HEADER_CRC, 0, 4u);
    printf("  [EXT] 主表头：存 0x%08x / IEEE CRC32 算 0x%08x\n",
           (unsigned)stored_hdr_crc,
           (unsigned)ext_crc32(hdr, ext_rd32(g_win_gpt_primary_header + EXT_OFF_HEADER_SIZE)));
    ext_expect(ext_crc32(hdr, 92u) == stored_hdr_crc,
               "主表头 CRC 必须与 Windows 写入的值一致（IEEE CRC32，不是 CRC32C）");

    /* 2）**条目数组 CRC**（主/备两侧）。 */
    stored_arr_crc = ext_rd32(g_win_gpt_primary_header + EXT_OFF_ARRAY_CRC);
    ext_expect(ext_crc32(g_win_gpt_primary_entries, 16384u) == stored_arr_crc,
               "主条目数组 CRC 必须一致");
    ext_expect(ext_crc32(g_win_gpt_backup_entries, 16384u) ==
                   ext_rd32(g_win_gpt_backup_header + EXT_OFF_ARRAY_CRC),
               "备份条目数组 CRC 必须一致");

    /* 3）**D0 的解析器必须能读它**（这条才是被测对象）。 */
    rc = d0_gpt_parse(g_win_gpt_primary_header, sizeof(g_win_gpt_primary_header),
                      g_win_gpt_primary_entries, sizeof(g_win_gpt_primary_entries),
                      g_win_gpt_backup_header, sizeof(g_win_gpt_backup_header),
                      g_win_gpt_backup_entries, sizeof(g_win_gpt_backup_entries), &t);
    ext_expect(rc == STFS_OK, "d0_gpt_parse(Windows GPT) 必须成功");
    if (rc == STFS_OK) {
        ext_expect(d0_gpt_verify_mirror(&t) == STFS_OK, "主/备必须互为镜像");

        /* 4）两个分区项：MSR [34,32768) 与 Basic data [32768,311168)。 */
        rc = d0_gpt_get_partitions(&t, parts, D0_MAX_PARTITIONS, &n);
        ext_expect(rc == STFS_OK, "取分区成功");
        ext_expect(n == 2u, "必须读出 2 个分区（MSR + Basic data）");
        if (rc == STFS_OK && n == 2u) {
            ext_expect(parts[0].start_lba == 34u && parts[0].count == 32734u,
                       "第 1 项 = MSR [34, 32768)");
            ext_expect(parts[1].start_lba == 32768u && parts[1].count == 278400u,
                       "第 2 项 = Basic data [32768, 311168)");
            for (i = 0u; i < n; ++i) {
                ext_expect(parts[i].present == 1u, "读出的分区项必须 present");
            }
        }
    }

    /* 5）负对照：把真表头的**载荷**改 1 位 ⇒ CRC 判据必须红（证明它真的有牙，
     *    而不是"反正都能过"）。 */
    f0 = g_ext_fail;
    memcpy(broken, g_win_gpt_primary_header, sizeof(broken));
    broken[EXT_ENT_OFF_FIRST] ^= 0x01u;
    rc = d0_gpt_parse(broken, sizeof(broken),
                      g_win_gpt_primary_entries, sizeof(g_win_gpt_primary_entries),
                      g_win_gpt_backup_header, sizeof(g_win_gpt_backup_header),
                      g_win_gpt_backup_entries, sizeof(g_win_gpt_backup_entries), &t);
    ext_expect(rc != STFS_OK, "主表头改 1 位 ⇒ 必须拒绝（不得静默接受）");
    printf("[D0-AC-D0.9-EXTWIN-NEG] %s\n", (g_ext_fail == f0) ? "PASS" : "FAIL");

    printf("[D0-AC-D0.9-EXTWIN] %s（外部真 GPT：CRC/镜像/两个分区项）\n",
           (g_ext_fail == 0) ? "PASS" : "FAIL");
    printf("    （外部 GPT 回归检查项 %d；失败 %d）\n", g_ext_checks, g_ext_fail);
    return g_ext_fail;
}
