/*
 * test/test_gpt.c — `AC-D0.8`（GPT 往返 + 主/备镜像）/ `AC-D0.9`（四类畸形可区分）
 *                    / `AC-D0.10`（主备不一致一律报错）/ `AC-D0.13`（GPT 优先）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。入口 `d0_run_gpt()` 由 `test_guid.c` 的 main 调用。
 *
 * 夹具全部在**栈上**构造（一张 GPT 表约 33 KiB，128 MiB 镜像的摆位），零动态分配。
 * 类型 GUID 的两串字节取自 `10-公共约定.md` §3 + §16.5（夹具例外见 `AC-D0.16`）。
 *
 * 夹具构造用本文件的 `t_crc32()` 重算 CRC（**IEEE CRC32**，UEFI 规范对 GPT 结构的要求；
 * 2026-11-27 前误用 CRC32C —— 两种算法见 `d0_part_table.c` 顶部注释）。那只是**造夹具**；
 * "独立复算"的独立性要求由 `test_gpt_independent.c` 用自备逐位 CRC 承担（`AC-D0.12`）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_part_table.h"
#include "d0_guid.h"
#include "safepath.h"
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

static uint32_t t_rd32(const uint8_t *p)
{
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void t_wr64(uint8_t *p, uint64_t v)
{
    t_wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    t_wr32(p + 4u, (uint32_t)(v >> 32));
}

static uint64_t t_rd64(const uint8_t *p)
{
    return (uint64_t)t_rd32(p) | ((uint64_t)t_rd32(p + 4u) << 32);
}

/* GPT 的 CRC 按 **UEFI 规范**：IEEE CRC32（反射 0xEDB88320），**不是** CRC32C。
 * 造夹具时用它重算 —— 与实现同一规范、不同实现（不调用 D0 的内部函数）。 */
static uint32_t t_crc32(const uint8_t *p, size_t n)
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

/* 重算某侧表头的 HeaderCRC32（造"两侧各自自洽但不一致"的夹具用）。 */
static void t_fix_header_crc(uint8_t *h)
{
    t_wr32(h + D0_GPT_OFF_HEADER_CRC, 0u);
    t_wr32(h + D0_GPT_OFF_HEADER_CRC, t_crc32(h, D0_GPT_HEADER_BYTES));
}

/* 类型 GUID 两串字节：来自 10-公共约定.md §3（分区标识表）+ §16.5（夹具例外，AC-D0.16） */
static const uint8_t GPT_TYPE_DISPLAY[D0_GUID_BYTES] = {
    0x13u, 0x07u, 0x3cu, 0x46u, 0xc0u, 0xdau, 0x46u, 0x96u,
    0x81u, 0x7fu, 0x6du, 0x12u, 0x90u, 0x25u, 0x15u, 0xe3u
};
static const uint8_t GPT_TYPE_ONDISK[D0_GUID_BYTES] = {
    0x46u, 0x3cu, 0x07u, 0x13u, 0xdau, 0xc0u, 0x96u, 0x46u,
    0x81u, 0x7fu, 0x6du, 0x12u, 0x90u, 0x25u, 0x15u, 0xe3u
};

/* 夹具：造 count 个分区，起始 64 + i*2048、长 2048；名称 "StFS<n>"。 */
static int gpt_build(d0_gpt_table_t *t, uint32_t count, uint64_t total_lbas)
{
    d0_partition_t parts[D0_MAX_PARTITIONS];
    d0_gpt_geom_t geom;
    uint32_t i, j;

    d0_zero(parts, sizeof(parts));
    d0_zero(&geom, sizeof(geom));
    geom.total_lbas = total_lbas;
    for (j = 0u; j < D0_GUID_BYTES; ++j) {
        geom.disk_guid[j] = (uint8_t)(0x30u + j);
    }
    for (i = 0u; i < count; ++i) {
        parts[i].start_lba = 64u + ((uint64_t)i * 2048u);
        parts[i].count = 2048u;
        for (j = 0u; j < D0_GUID_BYTES; ++j) {
            parts[i].type_guid[j] = GPT_TYPE_DISPLAY[j];
            parts[i].unique_guid[j] = (uint8_t)(0x10u + (i * 7u) + j);
        }
        parts[i].name[0] = 0x004Eu;      /* 'N' */
        parts[i].name[1] = 0x0058u;      /* 'X' */
        parts[i].name[2] = 0x0046u;      /* 'F' */
        parts[i].name[3] = 0x0053u;      /* 'S' */
        parts[i].name[4] = (uint16_t)(0x0030u + (i % 10u));
        parts[i].present = 1u;
    }
    return (d0_gpt_generate(parts, count, &geom, t) == STFS_OK) ? 1 : 0;
}

static size_t gpt_need(const d0_gpt_table_t *t)
{
    return (size_t)t->entry_count * (size_t)D0_GPT_ENTRY_BYTES;
}

static stfs_status_t gpt_try_parse(const d0_gpt_table_t *t, d0_gpt_table_t *out)
{
    size_t need = gpt_need(t);
    return d0_gpt_parse(t->primary.bytes, D0_GPT_HEADER_BYTES,
                        t->entries[0].bytes, need,
                        t->backup.bytes, D0_GPT_HEADER_BYTES,
                        t->backup_entries[0].bytes, need, out);
}

/*
 * 往返：表字节 → 描述 → 再生成 → 逐字节相同。
 * 描述层是有牙齿的（若生成只把原字节回抄，这条会退化成空断言；故比较的是**重新生成**的字节）。
 */
static int gpt_roundtrip(const d0_gpt_table_t *t, uint64_t total_lbas)
{
    d0_partition_t parts[D0_MAX_PARTITIONS];
    d0_gpt_geom_t geom;
    d0_gpt_table_t again;
    uint32_t n = 0u;

    if (d0_gpt_get_partitions(t, parts, D0_MAX_PARTITIONS, &n) != STFS_OK) {
        return 0;
    }
    d0_zero(&geom, sizeof(geom));
    geom.total_lbas = total_lbas;
    d0_guid_disk_to_display(t->primary.bytes + D0_GPT_OFF_DISK_GUID, geom.disk_guid);
    if (d0_gpt_generate(parts, n, &geom, &again) != STFS_OK) {
        return 0;
    }
    if (d0_same(t->primary.bytes, again.primary.bytes, D0_GPT_HEADER_BYTES) == 0) {
        return 0;
    }
    if (d0_same(t->backup.bytes, again.backup.bytes, D0_GPT_HEADER_BYTES) == 0) {
        return 0;
    }
    if (d0_same(t->entries[0].bytes, again.entries[0].bytes, D0_GPT_ENTRY_ARRAY_MIN_BYTES) == 0) {
        return 0;
    }
    if (d0_same(t->backup_entries[0].bytes, again.backup_entries[0].bytes,
                D0_GPT_ENTRY_ARRAY_MIN_BYTES) == 0) {
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- AC-D0.8 */

static void gpt_case_roundtrip(void)
{
    d0_gpt_table_t t;
    uint32_t cases = 0u;
    int f0 = g_fail;

    /* ① 1 条目 */
    d0_expect(gpt_build(&t, 1u, 262144u) == 1, "生成 1 条目");
    d0_expect(gpt_roundtrip(&t, 262144u) == 1, "1 条目：往返逐字节相同");
    d0_expect(d0_gpt_verify_mirror(&t) == STFS_OK, "1 条目：主/备互为镜像");
    d0_expect(d0_same(t.entries[0].bytes, GPT_TYPE_ONDISK, D0_GUID_BYTES) == 1,
              "条目里的类型 GUID 是**盘上序**（§16.5）");
    cases++;

    /* ② 128 条目（上限） */
    d0_expect(gpt_build(&t, D0_GPT_ENTRY_MIN, 524288u) == 1, "生成 128 条目");
    d0_expect(gpt_roundtrip(&t, 524288u) == 1, "128 条目：往返逐字节相同");
    d0_expect(d0_gpt_verify_mirror(&t) == STFS_OK, "128 条目：主/备互为镜像");
    {
        d0_partition_t got[D0_MAX_PARTITIONS];
        uint32_t n = 0u;
        d0_expect(d0_gpt_get_partitions(&t, got, D0_MAX_PARTITIONS, &n) == STFS_OK, "取 128 条目");
        d0_expect(n == D0_GPT_ENTRY_MIN, "128 个条目都被读出");
    }
    cases++;

    /* ③ 盘尾备份表：位置必须落在盘尾 */
    d0_expect(gpt_build(&t, 2u, 262144u) == 1, "生成 2 条目");
    d0_expect(t.primary_entry_lba == 2u, "主条目数组从 LBA 2 起");
    d0_expect(t.backup_header_lba == 262143u, "备份表头在盘的最后 LBA（LBA 1 的镜像）");
    /* 32 = 16 KiB / 512：测试侧按 UEFI 常量独立复算（§14.4 允许测试侧复算） */
    d0_expect(t.backup_entry_lba == (262143u - 32u), "备份条目数组紧邻备份表头之前（32 扇区）");
    d0_expect(t.disk_last_lba == 262143u, "盘末 LBA 记录正确");
    d0_expect(t.entry_count == D0_GPT_ENTRY_MIN, "条目数组按 UEFI 最小尺寸（128 条）");
    cases++;

    printf("[D0-AC-D0.8] %s cases=%u\n", (g_fail == f0) ? "PASS" : "FAIL", (unsigned)cases);
}

static void gpt_case_roundtrip_neg(void)
{
    d0_gpt_table_t t;
    d0_gpt_table_t out;
    size_t need;
    int f0 = g_fail;

    d0_expect(gpt_build(&t, 2u, 262144u) == 1, "夹具生成成功");
    need = gpt_need(&t);

    /* 控制：两侧齐备时**必须成功**（否则下面的"缺失报错"没有对照意义） */
    d0_expect(gpt_try_parse(&t, &out) == STFS_OK, "两侧齐备：解析成功");
    d0_expect(out.entry_count == t.entry_count, "解析出的条目数与盘上声明一致");

    /* 备份表缺失（NULL）⇒ 明确报错，不得静默用主表 */
    d0_expect(d0_gpt_parse(t.primary.bytes, D0_GPT_HEADER_BYTES, t.entries[0].bytes, need,
                           NULL, 0u, t.backup_entries[0].bytes, need, &out) == STFS_ERR_NOT_FOUND,
              "备份表缺失（NULL）⇒ STFS_ERR_NOT_FOUND");
    /* 备份表长度为 0 ⇒ 同上 */
    d0_expect(d0_gpt_parse(t.primary.bytes, D0_GPT_HEADER_BYTES, t.entries[0].bytes, need,
                           t.backup.bytes, 0u, t.backup_entries[0].bytes, need, &out)
              == STFS_ERR_NOT_FOUND,
              "备份表长度 0 ⇒ STFS_ERR_NOT_FOUND");
    /* 备份条目数组缺失 ⇒ 长度不足（同样是明确报错） */
    d0_expect(d0_gpt_parse(t.primary.bytes, D0_GPT_HEADER_BYTES, t.entries[0].bytes, need,
                           t.backup.bytes, D0_GPT_HEADER_BYTES, NULL, 0u, &out)
              == STFS_ERR_BUFFER_TOO_SMALL,
              "备份条目数组缺失 ⇒ STFS_ERR_BUFFER_TOO_SMALL");

    printf("[D0-AC-D0.8-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* ---------------------------------------------------------------- AC-D0.9 */

static void gpt_case_malformed(void)
{
    d0_gpt_table_t t;
    d0_gpt_table_t out;
    stfs_status_t rc_sig, rc_hcrc, rc_acrc, rc_len, rc_len2, rc;
    size_t need;
    uint32_t k;
    int f0 = g_fail;

    d0_expect(gpt_build(&t, 2u, 262144u) == 1, "夹具生成成功");
    need = gpt_need(&t);
    d0_expect(gpt_try_parse(&t, &out) == STFS_OK, "基线可解析");

    /* ① 签名非 "EFI PART" */
    d0_expect(gpt_build(&t, 2u, 262144u) == 1, "重建夹具");
    t.primary.bytes[0] ^= 0xFFu;
    rc_sig = gpt_try_parse(&t, &out);
    d0_expect(rc_sig == STFS_ERR_NOT_SUPPORTED, "签名非 EFI PART ⇒ STFS_ERR_NOT_SUPPORTED");
    d0_expect(d0_gpt_signature_ok(t.primary.bytes, D0_GPT_HEADER_BYTES) == 0, "签名判定为不合规");

    /* ② 表头 CRC32 不符（改保留字段，不重算 CRC） */
    d0_expect(gpt_build(&t, 2u, 262144u) == 1, "重建夹具");
    t.primary.bytes[D0_GPT_OFF_RESERVED] = 0x5Au;
    rc_hcrc = gpt_try_parse(&t, &out);
    d0_expect(rc_hcrc == STFS_ERR_CORRUPT, "表头 CRC32 不符 ⇒ STFS_ERR_CORRUPT");

    /* ③ 条目数组 CRC32 不符（改数组内容，不重算 CRC） */
    d0_expect(gpt_build(&t, 2u, 262144u) == 1, "重建夹具");
    t.entries[0].bytes[100] ^= 0xFFu;
    rc_acrc = gpt_try_parse(&t, &out);
    d0_expect(rc_acrc == STFS_ERR_INTEGRITY_UNCERTAIN,
              "条目数组 CRC32 不符 ⇒ STFS_ERR_INTEGRITY_UNCERTAIN");

    /* ④ 长度不足：表头 91 字节 / 条目数组少一字节 */
    d0_expect(gpt_build(&t, 2u, 262144u) == 1, "重建夹具");
    rc_len = d0_gpt_parse(t.primary.bytes, D0_GPT_HEADER_BYTES - 1u, t.entries[0].bytes, need,
                          t.backup.bytes, D0_GPT_HEADER_BYTES, t.backup_entries[0].bytes, need, &out);
    d0_expect(rc_len == STFS_ERR_BUFFER_TOO_SMALL, "表头 91 字节 ⇒ STFS_ERR_BUFFER_TOO_SMALL");
    rc_len2 = d0_gpt_parse(t.primary.bytes, D0_GPT_HEADER_BYTES, t.entries[0].bytes, need - 1u,
                           t.backup.bytes, D0_GPT_HEADER_BYTES, t.backup_entries[0].bytes, need,
                           &out);
    d0_expect(rc_len2 == STFS_ERR_BUFFER_TOO_SMALL, "条目数组少一字节 ⇒ STFS_ERR_BUFFER_TOO_SMALL");

    /* 四类必须返回**可区分**的码 */
    d0_expect(rc_sig != rc_hcrc && rc_sig != rc_acrc && rc_sig != rc_len &&
              rc_hcrc != rc_acrc && rc_hcrc != rc_len && rc_acrc != rc_len,
              "四类畸形的错误码两两可区分");
    printf("[D0-AC-D0.9] %s cases=4\n", (g_fail == f0) ? "PASS" : "FAIL");

    /* 负对照：逐类做**单字节**变异，必须每类都被抓（且基线不报错） */
    f0 = g_fail;
    for (k = 0u; k < 4u; ++k) {
        d0_expect(gpt_build(&t, 2u, 262144u) == 1, "重建夹具");
        switch (k) {
        case 0u:
            t.primary.bytes[0] ^= 0x01u;                       /* 签名 */
            break;
        case 1u:
            t.primary.bytes[D0_GPT_OFF_HEADER_CRC] ^= 0x01u;   /* 表头 CRC 字段 */
            break;
        case 2u:
            t.primary.bytes[D0_GPT_OFF_ENTRY_ARRAY_CRC] ^= 0x01u;  /* 条目数组 CRC 字段 */
            break;
        default:
            t.entries[0].bytes[5] ^= 0x40u;                    /* 条目数组内容 */
            break;
        }
        rc = gpt_try_parse(&t, &out);
        d0_expect(rc != STFS_OK, "单字节变异必须被抓");
    }
    printf("[D0-AC-D0.9-NEG] %s cases=4\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* --------------------------------------------------------------- AC-D0.10 */

static void gpt_case_backup_mismatch(void)
{
    d0_gpt_table_t t;
    d0_gpt_table_t out;
    stfs_status_t rc[8];
    uint32_t i;
    size_t need;
    int fields_ok;
    int f0 = g_fail;

    d0_expect(gpt_build(&t, 3u, 262144u) == 1, "夹具生成成功");
    need = gpt_need(&t);

    /* 0）控制：基线必须解析成功 */
    rc[0] = gpt_try_parse(&t, &out);
    d0_expect(rc[0] == STFS_OK, "基线可解析（否则下面的不一致用例没有对照）");

    /* 1）HeaderCRC32：改动备份表头的 CRC 字段本身 ⇒ 该侧自校验不过 */
    d0_expect(gpt_build(&t, 3u, 262144u) == 1, "重建夹具");
    t.backup.bytes[D0_GPT_OFF_HEADER_CRC] ^= 0x5Au;
    rc[1] = gpt_try_parse(&t, &out);

    /* 2）PartitionEntryLBA：备份侧 +1（并重算该侧 CRC ⇒ 两侧各自自洽仍被抓） */
    d0_expect(gpt_build(&t, 3u, 262144u) == 1, "重建夹具");
    t_wr64(t.backup.bytes + D0_GPT_OFF_ENTRY_LBA,
           t_rd64(t.backup.bytes + D0_GPT_OFF_ENTRY_LBA) + 1u);
    t_fix_header_crc(t.backup.bytes);
    rc[2] = gpt_try_parse(&t, &out);

    /* 3）NumberOfPartitionEntries：备份侧 128 → 64 */
    d0_expect(gpt_build(&t, 3u, 262144u) == 1, "重建夹具");
    t_wr32(t.backup.bytes + D0_GPT_OFF_ENTRY_COUNT, 64u);
    t_fix_header_crc(t.backup.bytes);
    rc[3] = gpt_try_parse(&t, &out);

    /* 4）FirstUsableLBA：备份侧 +1 */
    d0_expect(gpt_build(&t, 3u, 262144u) == 1, "重建夹具");
    t_wr64(t.backup.bytes + D0_GPT_OFF_FIRST_USABLE,
           t_rd64(t.backup.bytes + D0_GPT_OFF_FIRST_USABLE) + 1u);
    t_fix_header_crc(t.backup.bytes);
    rc[4] = gpt_try_parse(&t, &out);

    /* 5）LastUsableLBA：备份侧 -1 */
    d0_expect(gpt_build(&t, 3u, 262144u) == 1, "重建夹具");
    t_wr64(t.backup.bytes + D0_GPT_OFF_LAST_USABLE,
           t_rd64(t.backup.bytes + D0_GPT_OFF_LAST_USABLE) - 1u);
    t_fix_header_crc(t.backup.bytes);
    rc[5] = gpt_try_parse(&t, &out);

    /* 6）条目数组内容：备份数组改一字节 + 重算备份条目 CRC 与表头 CRC（两侧各自自洽） */
    d0_expect(gpt_build(&t, 3u, 262144u) == 1, "重建夹具");
    t.backup_entries[0].bytes[D0_GPT_ENTRY_OFF_FIRST_LBA] ^= 0xFFu;
    t_wr32(t.backup.bytes + D0_GPT_OFF_ENTRY_ARRAY_CRC,
           t_crc32(t.backup_entries[0].bytes, need));
    t_fix_header_crc(t.backup.bytes);
    rc[6] = gpt_try_parse(&t, &out);

    fields_ok = 1;
    for (i = 1u; i <= 6u; ++i) {
        if (rc[i] == STFS_OK) {
            fields_ok = 0;
        }
    }
    d0_expect(fields_ok == 1, "六个关键字段各造一例不一致：必须全部报错");
    d0_expect(rc[2] == D0_ERR_BACKUP_MISMATCH && rc[3] == D0_ERR_BACKUP_MISMATCH &&
              rc[4] == D0_ERR_BACKUP_MISMATCH && rc[5] == D0_ERR_BACKUP_MISMATCH &&
              rc[6] == D0_ERR_BACKUP_MISMATCH,
              "备份不一致必须报「备份表不一致」码（不静默选边）");
    printf("[D0-AC-D0.10] %s fields=6\n", (g_fail == f0) ? "PASS" : "FAIL");

    /* 负对照：两个方向的损坏都必须在场时一律报错（管理面不降级） */
    f0 = g_fail;
    /* 7）主表损坏 + 备份完好 */
    d0_expect(gpt_build(&t, 3u, 262144u) == 1, "重建夹具");
    t.entries[0].bytes[33] ^= 0xFFu;
    rc[0] = gpt_try_parse(&t, &out);
    d0_expect(rc[0] != STFS_OK, "主表损坏 + 备份完好 ⇒ 必须报错");
    /* 8）备份表损坏 + 主表完好 */
    d0_expect(gpt_build(&t, 3u, 262144u) == 1, "重建夹具");
    t.backup.bytes[D0_GPT_OFF_RESERVED] ^= 0xFFu;
    rc[1] = gpt_try_parse(&t, &out);
    d0_expect(rc[1] != STFS_OK, "备份表损坏 + 主表完好 ⇒ 必须报错");
    printf("[D0-AC-D0.10-NEG] %s cases=8\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* --------------------------------------------------------------- AC-D0.13 */

static void gpt_case_priority(void)
{
    d0_gpt_table_t t;
    d0_mbr_table_t prot;
    d0_mbr_table_t m2;
    d0_mbr_sector_t lba0;
    d0_partition_t p;
    d0_partition_t got[D0_MAX_PARTITIONS];
    uint8_t no_gpt[D0_GPT_HEADER_BYTES];
    d0_table_kind_t kind = D0_TABLE_NONE;
    uint32_t n = 0u;
    uint32_t j;
    stfs_status_t rc;
    int f0 = g_fail;

    d0_expect(gpt_build(&t, 1u, 262144u) == 1, "GPT 夹具生成成功");

    /* 保护性 MBR：类型 0xEE（UEFI 规范固定值，**不是** StFS 类型标识），覆盖 [1, 末] */
    d0_zero(&prot, sizeof(prot));
    d0_zero(&p, sizeof(p));
    p.type_byte = D0_MBR_TYPE_PROTECTIVE;
    p.start_lba = 1u;
    p.count = 262144u - 1u;
    d0_expect(d0_mbr_add_partition(&prot, &p, NULL) == STFS_OK, "保护性 MBR 夹具");
    d0_expect(d0_mbr_generate(&prot, lba0.bytes, sizeof(lba0.bytes)) == STFS_OK, "保护性 MBR 生成");

    rc = d0_disk_classify(lba0.bytes, sizeof(lba0.bytes), t.primary.bytes,
                          D0_GPT_HEADER_BYTES, &kind);
    d0_expect(rc == STFS_OK, "分类成功");
    d0_expect(kind == D0_TABLE_GPT, "LBA1 有合法 GPT ⇒ 必须优先识别为 GPT");
    d0_expect(d0_gpt_get_partitions(&t, got, D0_MAX_PARTITIONS, &n) == STFS_OK, "取 GPT 分区");
    d0_expect(n == 1u, "只上报 GPT 里的 1 个分区");
    for (j = 0u; j < n; ++j) {
        d0_expect(got[j].type_byte != D0_MBR_TYPE_PROTECTIVE,
                  "保护性 MBR 不得作为用户分区上报");
    }
    /* 反向证明：LBA0 上**确实**有一个 0xEE 条目（否则上面那条"没上报"是空的） */
    d0_expect(d0_mbr_parse(lba0.bytes, sizeof(lba0.bytes), &m2) == STFS_OK, "LBA0 可解析为 MBR");
    d0_expect(m2.count == 1u && m2.parts[0].type_byte == D0_MBR_TYPE_PROTECTIVE,
              "LBA0 确实是保护性 MBR（含 0xEE 条目）");
    printf("[D0-AC-D0.13] %s mode=gpt\n", (g_fail == f0) ? "PASS" : "FAIL");

    /* 负对照：保护性 MBR + LBA1 无 GPT 签名 ⇒ 必须报错（不得把 0xEE 当普通分区） */
    f0 = g_fail;
    d0_zero(no_gpt, sizeof(no_gpt));
    kind = D0_TABLE_NONE;
    rc = d0_disk_classify(lba0.bytes, sizeof(lba0.bytes), no_gpt, D0_GPT_HEADER_BYTES, &kind);
    d0_expect(rc != STFS_OK, "保护性 MBR 而无 GPT 签名 ⇒ 必须报错");
    d0_expect(kind == D0_TABLE_NONE, "不得退化成 MBR 上报");
    printf("[D0-AC-D0.13-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

int d0_run_gpt(void)
{
    gpt_case_roundtrip();
    gpt_case_roundtrip_neg();
    gpt_case_malformed();
    gpt_case_backup_mismatch();
    gpt_case_priority();
    printf("    （GPT 检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}
