/*
 * test/test_gpt_independent.c — `AC-D0.12`：**不引用 D0 符号的独立解析器**
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。
 *
 * 判据（`AC-D0.12`）：
 *   · 独立解析器按 UEFI 规范**手写偏移**读 D0 生成的 GPT 字节；
 *   · 它**自己复算** `"EFI PART"` 签名、`HeaderSize`、`HeaderCRC32` 与条目数组 CRC32；
 *   · 读出的分区集合（起始/末尾 LBA、类型 GUID、唯一 GUID、名称）与输入描述**逐字段相同**；
 *   · CRC 用**自备的逐位实现**（本文件内的静态函数），**不调用** D0 或包 20 的任何函数——
 *     否则就成了"D0 自己算错自己验过"。
 *
 * 本文件先用标准校验向量证明"自备 CRC 是对的"：如果 CRC 实现本身错了，
 * 后面的"不匹配"就是假红——所以这条控制不能省。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_part_table.h"
#include <stdio.h>

/* ---- 独立解析器的数据结构（本文件自建，不是 D0 的类型） ---- */
typedef struct ind_part {
    uint64_t start_lba;
    uint64_t last_lba;
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint16_t name[36];
} ind_part_t;

/* ---- 自备 **IEEE CRC32**（反射 0xEDB88320；逐位实现，与任何别处实现无关） ----
 *
 * ★ 2026-11-27 修：原来这里写的是 **CRC32C**（0x82F63B78）—— 那是 StFS 自有结构用的算法，
 *   但 GPT 是 **UEFI 规范**定义的结构，规范要的是 IEEE CRC32。两边都用同一个错算法，
 *   于是「独立解析器」和 D0 一起错、互相验证通过（正是「自己验自己」的盲区）。
 *   现在本文件按**规范**实现；D0 也按规范生成/解析 —— 两者独立但同规范。 */
static uint32_t ind_crc32(const uint8_t *p, size_t n)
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

static uint32_t ind_rd32(const uint8_t *p)
{
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t ind_rd64(const uint8_t *p)
{
    return (uint64_t)ind_rd32(p) | ((uint64_t)ind_rd32(p + 4u) << 32);
}

/* GPT 表头字段偏移（UEFI 规范，手写字面量：本文件刻意不引用 D0 的偏移宏） */
#define IND_OFF_HEADER_SIZE 12u
#define IND_OFF_HEADER_CRC  16u
#define IND_OFF_ENTRY_COUNT 80u
#define IND_OFF_ENTRY_SIZE  84u
#define IND_OFF_ARRAY_CRC   88u

/* GPT 条目字段偏移（同上） */
#define IND_ENT_OFF_TYPE_GUID   0u
#define IND_ENT_OFF_UNIQUE_GUID 16u
#define IND_ENT_OFF_FIRST_LBA   32u
#define IND_ENT_OFF_LAST_LBA    40u
#define IND_ENT_OFF_NAME        56u

/* 头两个字段小端、第三/第四原序：EFI_GUID 混合端序 → 书写序（独立实现） */
static void ind_guid_to_display(const uint8_t *disk, uint8_t out[16])
{
    uint32_t i;
    out[0] = disk[3];
    out[1] = disk[2];
    out[2] = disk[1];
    out[3] = disk[0];
    out[4] = disk[5];
    out[5] = disk[4];
    out[6] = disk[7];
    out[7] = disk[6];
    for (i = 8u; i < 16u; ++i) {
        out[i] = disk[i];
    }
}

/*
 * 独立解析：1 = 成功，0 = 失败。
 * 全部偏移手写；CRC 自备；不引用 D0 任何符号。
 */
static int ind_parse(const uint8_t *hdr, const uint8_t *entries,
                     ind_part_t *out, uint32_t cap, uint32_t *out_n,
                     uint32_t *out_ec, uint32_t *out_hdr_crc, uint32_t *out_arr_crc)
{
    uint8_t tmp[92];
    uint32_t ec, i, j, n = 0u;
    size_t need;

    /* 签名 "EFI PART"（逐字符对照） */
    if (!(hdr[0] == 'E' && hdr[1] == 'F' && hdr[2] == 'I' && hdr[3] == ' ' &&
          hdr[4] == 'P' && hdr[5] == 'A' && hdr[6] == 'R' && hdr[7] == 'T')) {
        return 0;
    }
    if (ind_rd32(hdr + IND_OFF_HEADER_SIZE) != 92u) {
        return 0;
    }
    for (i = 0u; i < 92u; ++i) {
        tmp[i] = hdr[i];
    }
    tmp[IND_OFF_HEADER_CRC] = 0u;
    tmp[IND_OFF_HEADER_CRC + 1u] = 0u;
    tmp[IND_OFF_HEADER_CRC + 2u] = 0u;
    tmp[IND_OFF_HEADER_CRC + 3u] = 0u;
    *out_hdr_crc = ind_crc32(tmp, 92u);
    if (*out_hdr_crc != ind_rd32(hdr + IND_OFF_HEADER_CRC)) {
        return 0;
    }
    if (ind_rd32(hdr + IND_OFF_ENTRY_SIZE) != 128u) {
        return 0;
    }
    ec = ind_rd32(hdr + IND_OFF_ENTRY_COUNT);
    /* 注意：NumberOfPartitionEntries 是**条目数组**的条目数（最小 128），
     * 不是"要输出的分区数"（输出容量由 cap 管，见下面的逐条判）。 */
    if (ec == 0u || ec > 128u) {
        return 0;
    }
    need = (size_t)ec * 128u;
    *out_arr_crc = ind_crc32(entries, need);
    if (*out_arr_crc != ind_rd32(hdr + IND_OFF_ARRAY_CRC)) {
        return 0;
    }

    for (i = 0u; i < ec; ++i) {
        const uint8_t *e = entries + ((size_t)i * 128u);
        int empty = 1;
        for (j = 0u; j < 16u; ++j) {
            if (e[j] != 0u) {
                empty = 0;
            }
        }
        if (empty != 0) {
            continue;
        }
        if (n >= cap) {
            return 0;
        }
        ind_guid_to_display(e + IND_ENT_OFF_TYPE_GUID, out[n].type_guid);
        ind_guid_to_display(e + IND_ENT_OFF_UNIQUE_GUID, out[n].unique_guid);
        out[n].start_lba = ind_rd64(e + IND_ENT_OFF_FIRST_LBA);
        out[n].last_lba = ind_rd64(e + IND_ENT_OFF_LAST_LBA);
        for (j = 0u; j < 36u; ++j) {
            out[n].name[j] = (uint16_t)((uint16_t)e[IND_ENT_OFF_NAME + (2u * j)] |
                                        ((uint16_t)e[IND_ENT_OFF_NAME + (2u * j) + 1u] << 8));
        }
        n += 1u;
    }
    *out_n = n;
    *out_ec = ec;
    return 1;
}

/* ------------------------------------------------------------------ 用例 */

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

/* 类型 GUID 显示序：来自 10-公共约定.md §3 + §16.5（夹具例外见 AC-D0.16） */
static const uint8_t IND_TYPE_DISPLAY[16] = {
    0x13u, 0x07u, 0x3cu, 0x46u, 0xc0u, 0xdau, 0x46u, 0x96u,
    0x81u, 0x7fu, 0x6du, 0x12u, 0x90u, 0x25u, 0x15u, 0xe3u
};

int d0_run_gpt_independent(void)
{
    d0_partition_t in[3];
    d0_gpt_geom_t geom;
    d0_gpt_table_t tbl;
    ind_part_t got[3];
    uint32_t n = 0u, ec = 0u, hdr_crc = 0u, arr_crc = 0u;
    uint32_t i, j;
    int ok;
    int f0;

    /* 0）先证明**自备 CRC 是对的**（标准校验向量；否则后面的判据全是假红） */
    f0 = g_fail;
    {
        static const uint8_t chk[9] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
        uint8_t zeros[32];
        d0_zero(zeros, sizeof(zeros));
        /* IEEE CRC32 的标准校验向量（**按规范**取值，不是按现状凑）：
         *   "123456789" ⇒ 0xCBF43926；32 个 0x00 ⇒ 0x190A55AD。
         * 这两个值可用任何 CRC-32/ISO-HDLC 实现独立复核（zlib.crc32 同值）。 */
        d0_expect(ind_crc32(chk, 9u) == 0xCBF43926u,
                  "自备 IEEE CRC32 必须命中规范校验值 0xCBF43926（123456789）");
        d0_expect(ind_crc32(zeros, 32u) == 0x190A55ADu,
                  "自备 IEEE CRC32 对 32 个 0x00 必须得 0x190A55AD");
    }

    /* 1）用 D0 生成（被测对象），再由独立解析器读 */
    d0_zero(in, sizeof(in));
    d0_zero(&geom, sizeof(geom));
    geom.total_lbas = 262144u;
    for (j = 0u; j < 16u; ++j) {
        geom.disk_guid[j] = (uint8_t)(0x70u + j);
    }
    for (i = 0u; i < 3u; ++i) {
        in[i].start_lba = 2048u + ((uint64_t)i * 8192u);
        in[i].count = 4096u;
        for (j = 0u; j < 16u; ++j) {
            in[i].type_guid[j] = IND_TYPE_DISPLAY[j];
            in[i].unique_guid[j] = (uint8_t)(0x40u + (i * 9u) + j);
        }
        in[i].name[0] = 0x004Eu;
        in[i].name[1] = 0x0058u;
        in[i].name[2] = 0x0046u;
        in[i].name[3] = 0x0053u;
        in[i].name[4] = (uint16_t)(0x0031u + i);
        in[i].present = 1u;
    }
    d0_expect(d0_gpt_generate(in, 3u, &geom, &tbl) == STFS_OK, "D0 生成 GPT 成功");

    ok = ind_parse(tbl.primary.bytes, tbl.entries[0].bytes, got, 3u, &n, &ec,
                   &hdr_crc, &arr_crc);
    d0_expect(ok == 1, "独立解析器解析成功（自备 CRC 复算必须匹配）");
    d0_expect(ec == tbl.entry_count, "独立读出的条目数 == D0 声明值");
    d0_expect(n == 3u, "独立解析器读出 3 个分区");

    for (i = 0u; i < n && i < 3u; ++i) {
        d0_expect(got[i].start_lba == in[i].start_lba, "起始 LBA 逐字段相同");
        d0_expect(got[i].last_lba == (in[i].start_lba + in[i].count - 1u),
                  "末尾 LBA 逐字段相同");
        for (j = 0u; j < 16u; ++j) {
            d0_expect(got[i].type_guid[j] == in[i].type_guid[j], "类型 GUID 逐字节相同");
            d0_expect(got[i].unique_guid[j] == in[i].unique_guid[j], "唯一 GUID 逐字节相同");
        }
        for (j = 0u; j < 36u; ++j) {
            d0_expect(got[i].name[j] == in[i].name[j], "名称逐单元相同");
        }
    }
    printf("[D0-AC-D0.12] %s entries=%u\n", (g_fail == f0) ? "PASS" : "FAIL", (unsigned)n);

    /* 负对照：独立复算的 CRC 与盘上记录必须一致（不匹配即 FAIL —— 防"自己算错自己验过"） */
    f0 = g_fail;
    d0_expect(hdr_crc == ind_rd32(tbl.primary.bytes + IND_OFF_HEADER_CRC),
              "主表头 CRC：独立复算 == 盘上记录");
    d0_expect(arr_crc == ind_rd32(tbl.primary.bytes + IND_OFF_ARRAY_CRC),
              "条目数组 CRC：独立复算 == 盘上记录");
    {
        uint32_t bh_crc = 0u, ba_crc = 0u, bn = 0u, bec = 0u;
        ind_part_t bgot[3];
        ok = ind_parse(tbl.backup.bytes, tbl.backup_entries[0].bytes, bgot, 3u, &bn, &bec,
                       &bh_crc, &ba_crc);
        d0_expect(ok == 1, "备份侧同样可被独立解析（主/备镜像）");
        d0_expect(bn == n, "主/备读出的分区数一致");
        d0_expect(d0_same(bgot[0].type_guid, got[0].type_guid, 16u) == 1,
                  "主/备读出的类型 GUID 逐字节相同");
        d0_expect(bh_crc == ind_rd32(tbl.backup.bytes + IND_OFF_HEADER_CRC),
                  "备份表头 CRC：独立复算 == 盘上记录");
        d0_expect(ba_crc == ind_rd32(tbl.backup.bytes + IND_OFF_ARRAY_CRC),
                  "备份条目数组 CRC：独立复算 == 盘上记录");
    }
    printf("[D0-AC-D0.12-NEG] %s hdr_crc=%08x arr_crc=%08x\n",
           (g_fail == f0) ? "PASS" : "FAIL", (unsigned)hdr_crc, (unsigned)arr_crc);

    printf("    （GPT 独立解析检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}
