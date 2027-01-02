/*
 * test_volhead.c — 卷头 v3（task-200）的验收用例：7 格判定 + 写读回环 + 有牙 + 三端翻译表
 * ============================================================================
 * 归属：开发包 `20-兼容层与安全路径` 的测试面（对应交付物 `stfs_volhead.c`）。
 *
 * 判据（本卡四条，逐条对应 `docs/VOLHEAD-LANDING-2026-12-16.md` §2）：
 *   ① **7 格用例**：外来卷 / 干净 v3 / v3+压缩位 / v4 无位 / v4+有位 / 未知 incompat / 旧版本（无卷头），
 *      每格给出结论类 + 原因位（读数面，不是评价）；
 *   ② **写读回环逐字节等**：`stfs_volhead_build()` 写出去的 512 B 读回来与**期望字节**逐字节相同，
 *      且 reserved/reserved0/flags 全 0、末两字节恒为 'F','S'（永不为 55 AA）、无 x86 跳转；
 *   ③ **旧卷必须被如实拒绝**：LEGACY（分类码 + 可给出旧版本号），**不是** V3、**不是**只读降级；
 *   ④ **有牙**：逐字节翻转受保护区间 ⇒ 必红；reserved 写非零 ⇒ 必红；主副不一致按 §3.5 逐条判。
 *
 * 变异负对照（`-DSTFS_VH_MUT_*`，默认 0）：见 `stfs_volhead.c` 头注释；由 `mutate.py` 跑。
 *
 * 计数接口：本文件**不**自带 main、不改本包既有 CHECK 宏；由 `test/test_main.c` 的
 *   `run_test()` 调 `stfs_test_volhead_run()` 回填（与 test_crc32c_hw.c 同一口径）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "stfs_volhead.h"
#include "safepath.h"

#include <stdio.h>
#include <string.h>

static int g_checks;
static int g_fails;

static void vcheck(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        g_fails++;
        printf("    FAIL %s\n", what);
    }
}

/* ------------------------------------------------------------------ 本地的字节助手 */
static uint32_t tw32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void tw_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* 重算两段 CRC（用例改字段后必须自己重算 —— 那是"造夹具"，不是"实现"）。 */
static void tw_recompute(uint8_t *sec)
{
    tw_wr32(sec + STFS_VOLHEAD_OFF_HEAD_CRC32C,
            stfs_sp_crc32c(sec + STFS_VOLHEAD_HEAD_CRC_FIRST,
                           (size_t)(STFS_VOLHEAD_HEAD_CRC_END - STFS_VOLHEAD_HEAD_CRC_FIRST)));
    tw_wr32(sec + STFS_VOLHEAD_OFF_TAIL_CRC32C,
            stfs_sp_crc32c(sec + STFS_VOLHEAD_TAIL_CRC_FIRST,
                           (size_t)(STFS_VOLHEAD_TAIL_CRC_END - STFS_VOLHEAD_TAIL_CRC_FIRST)));
}

static void tw_wr64(uint8_t *p, uint64_t v)
{
    tw_wr32(p, (uint32_t)(v & 0xFFFFFFFFull));
    tw_wr32(p + 4, (uint32_t)(v >> 32));
}

/* ------------------------------------------------------------------ 夹具 */
static uint64_t g_case_no;

static void tw_mk_clean(uint8_t *pri, uint8_t *cpy, uint64_t gen)
{
    stfs_volhead_params_t p;
    uint32_t i;

    memset(&p, 0, sizeof(p));
    p.struct_size = (uint32_t)sizeof(p);
    p.bytes_per_sector = STFS_VOLHEAD_BPS_512;
    p.cluster_size = STFS_VOLHEAD_CLUSTER_MIN;
    p.total_sectors = 1048576ull;
    p.head_generation = gen;
    p.format_tool_ver = 0u;
    for (i = 0u; i < STFS_VOLHEAD_UUID_BYTES; i++) {
        p.volume_uuid[i] = (uint8_t)(0x10u + i);
    }
    for (i = 0u; i < 12u; i++) {
        p.volume_label[i] = (uint16_t)('A' + (uint16_t)i);
    }
    p.self_lba = STFS_VOLHEAD_PRIMARY_LBA;
    (void)stfs_volhead_build(pri, &p);
    p.self_lba = STFS_VOLHEAD_COPY_LBA;
    (void)stfs_volhead_build(cpy, &p);
}

static void tw_mk_legacy(uint8_t *s0, uint8_t *s2, uint32_t ledger_struct_size)
{
    /* R-05：旧 v2 的 BPB/OEM/55AA 首扇区不再参与归类；旧卷证据只看 LBA2 的总账魔数。 */
    memset(s0, 0, STFS_VOLHEAD_STRUCT_SIZE);
    memset(s2, 0, STFS_VOLHEAD_STRUCT_SIZE);
    memcpy(s2, "STFSLDG1", 8u);   /* v2/v1 的精简超级块在偏移 1024 */
    tw_wr32(s2 + 8, ledger_struct_size);
    tw_wr32(s2 + 12, (ledger_struct_size == 36u) ? 1u : 2u);
}

/* 旧 v2 的 BPB 形状首扇区（OEM STFS + 55AA），但**没有**总账魔数：R-05 后不得再当旧卷证据。 */
static void tw_mk_bpb_only(uint8_t *s0, uint8_t *s2)
{
    memset(s0, 0, STFS_VOLHEAD_STRUCT_SIZE);
    memset(s2, 0, STFS_VOLHEAD_STRUCT_SIZE);
    s0[0] = 0xEBu; s0[1] = 0x52u; s0[2] = 0x90u;
    memcpy(s0 + 3, "STFS    ", 8u);
    s0[0x1FE] = 0x55u; s0[0x1FF] = 0xAAu;
}

static void tw_mk_random(uint8_t *sec, uint32_t seed)
{
    uint32_t i;
    uint32_t x = seed | 1u;

    for (i = 0u; i < STFS_VOLHEAD_STRUCT_SIZE; i++) {
        x = x * 1103515245u + 12345u;
        sec[i] = (uint8_t)((x >> 16) & 0xFFu);
    }
}

/* 调 decide 并打印读数（证据面：一行一格）。 */
static uint32_t tw_case(const char *label, const uint8_t *s0, const uint8_t *s2,
                        uint32_t want_cls, uint32_t want_detail)
{
    stfs_volhead_t v;
    uint32_t detail_ok;

    memset(&v, 0, sizeof(v));
    v.struct_size = (uint32_t)sizeof(v);
    (void)stfs_volhead_decide(s0, STFS_VOLHEAD_STRUCT_SIZE, s2, STFS_VOLHEAD_STRUCT_SIZE, &v);
    g_case_no++;
    detail_ok = (want_detail == 0u) ? 1u : ((v.detail & want_detail) != 0u);
    printf("      CASE %-22s verdict=%u detail=0x%05x degraded=%u\n",
           label, v.verdict, v.detail, v.degraded);
    vcheck(v.verdict == want_cls, label);
    vcheck(detail_ok != 0u, label);
    return v.verdict;
}

/* ------------------------------------------------------------------ ① 7 格用例 */
static void tw_seven_cells(void)
{
    uint8_t z0[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t z2[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t p0[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t p2[STFS_VOLHEAD_STRUCT_SIZE];

    printf("    [1] 7 格判定（外来 / 干净 v3 / v3+压缩位 / v4 无位 / v4+有位 / 未知 incompat / 旧卷）\n");

    /* ① 外来卷：全零 + 随机（都不带 STFSHEAD）⇒ FOREIGN（合法答案，不是错误） */
    memset(z0, 0, sizeof(z0));
    memset(z2, 0, sizeof(z2));
    (void)tw_case("foreign-allzero", z0, z2, STFS_VH_CLASS_FOREIGN, 0u);
    tw_mk_random(z0, 0x51A7u);
    tw_mk_random(z2, 0x9E31u);
    (void)tw_case("foreign-random", z0, z2, STFS_VH_CLASS_FOREIGN, 0u);

    /* ② 干净 v3 ⇒ 放行 */
    tw_mk_clean(p0, p2, 7ull);
    (void)tw_case("clean-v3", p0, p2, STFS_VH_CLASS_V3, 0u);

    /* ③ v3 + 压缩位（incompat bit0）⇒ 如实拒（REFUSED_FEATURE + 压缩位原因） */
    tw_mk_clean(p0, p2, 7ull);
    tw_wr64(p0 + STFS_VOLHEAD_OFF_INCOMPAT_BITS, STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION);
    tw_wr64(p2 + STFS_VOLHEAD_OFF_INCOMPAT_BITS, STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION);
    tw_recompute(p0);
    tw_recompute(p2);
    (void)tw_case("v3+compression-bit", p0, p2, STFS_VH_CLASS_REFUSED_FEATURE,
                  STFS_VH_DETAIL_INCOMPAT_COMPRESSION);

    /* ④ v4 无位 ⇒ 未来版本（版本判定**先于**特性位） */
    tw_mk_clean(p0, p2, 7ull);
    tw_wr32(p0 + STFS_VOLHEAD_OFF_VERSION, 4u);
    tw_wr32(p2 + STFS_VOLHEAD_OFF_VERSION, 4u);
    tw_recompute(p0);
    tw_recompute(p2);
    (void)tw_case("v4-no-bit", p0, p2, STFS_VH_CLASS_REFUSED_VERSION, STFS_VH_DETAIL_FUTURE_VERSION);

    /* ⑤ v4 + 有位 ⇒ 仍是「未来版本」（版本在前，特性位根本没被评） */
    tw_mk_clean(p0, p2, 7ull);
    tw_wr32(p0 + STFS_VOLHEAD_OFF_VERSION, 4u);
    tw_wr32(p2 + STFS_VOLHEAD_OFF_VERSION, 4u);
    tw_wr64(p0 + STFS_VOLHEAD_OFF_INCOMPAT_BITS, STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION);
    tw_wr64(p2 + STFS_VOLHEAD_OFF_INCOMPAT_BITS, STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION);
    tw_recompute(p0);
    tw_recompute(p2);
    {
        stfs_volhead_t v;

        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(p0, STFS_VOLHEAD_STRUCT_SIZE, p2, STFS_VOLHEAD_STRUCT_SIZE, &v);
        printf("      CASE %-22s verdict=%u detail=0x%05x degraded=%u\n",
               "v4+compression-bit", v.verdict, v.detail, v.degraded);
        vcheck(v.verdict == STFS_VH_CLASS_REFUSED_VERSION, "v4+位 ⇒ REFUSED_VERSION");
        vcheck((v.detail & STFS_VH_DETAIL_INCOMPAT_COMPRESSION) == 0u,
               "v4+位 ⇒ 版本先判，不读 incompat（原因位里不得出现压缩位）");
    }

    /* ⑥ 未知 incompat（bit5）⇒ 如实拒（REFUSED_FEATURE + 未知位原因） */
    tw_mk_clean(p0, p2, 7ull);
    tw_wr64(p0 + STFS_VOLHEAD_OFF_INCOMPAT_BITS, 0x20ull);
    tw_wr64(p2 + STFS_VOLHEAD_OFF_INCOMPAT_BITS, 0x20ull);
    tw_recompute(p0);
    tw_recompute(p2);
    (void)tw_case("unknown-incompat", p0, p2, STFS_VH_CLASS_REFUSED_FEATURE,
                  STFS_VH_DETAIL_INCOMPAT_UNKNOWN);

    /* ⑦ 旧版本（无卷头）：v2 / v1 两种 ⇒ 如实拒（LEGACY + 旧版本号）；**不许**静默只读 */
    tw_mk_legacy(z0, z2, 128u);
    (void)tw_case("legacy-v2", z0, z2, STFS_VH_CLASS_LEGACY, STFS_VH_DETAIL_LEGACY_V2);
    tw_mk_legacy(z0, z2, 36u);
    (void)tw_case("legacy-v1", z0, z2, STFS_VH_CLASS_LEGACY, STFS_VH_DETAIL_LEGACY_V1);
    /* R-05 负判据：只有旧 v2 的 BPB/OEM/55AA 首扇区、没有总账魔数 ⇒ FOREIGN（不再靠 BPB 认旧卷） */
    tw_mk_bpb_only(z0, z2);
    (void)tw_case("bpb-only-foreign", z0, z2, STFS_VH_CLASS_FOREIGN, 0u);

    /* 旧卷负判据：把「旧卷判成 V3」当成缺陷钉住（变异 ACCEPT_LEGACY 会让这条红） */
    {
        stfs_volhead_t v;

        tw_mk_legacy(z0, z2, 128u);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(z0, STFS_VOLHEAD_STRUCT_SIZE, z2, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict != STFS_VH_CLASS_V3, "旧卷不得被当成可读的 v3（政策：不静默只读降级）");
        vcheck(v.verdict == STFS_VH_CLASS_LEGACY, "旧卷的分类码必须是 LEGACY（需重格式化）");
        vcheck(stfs_volhead_verify(z0, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, NULL) ==
                   STFS_ERR_CORRUPT,
               "旧卷单扇区校验 ⇒ CORRUPT（不是「本版不读」也不是 OK）");
    }
}

/* ------------------------------------------------------------------ ② 写读回环 + 无引导语义 */
static void tw_roundtrip(void)
{
    static const uint8_t k_magic[8] = { 'S', 'T', 'F', 'S', 'H', 'E', 'A', 'D' };
    uint8_t p0[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t p2[STFS_VOLHEAD_STRUCT_SIZE];
    stfs_volhead_t v0;
    stfs_volhead_t v2;
    uint32_t i;

    printf("    [2] 写读回环：512 B 逐字节等（含 reserved 必须为零）\n");
    memset(p0, 0xCC, sizeof(p0));   /* 哨兵：构造必须先整扇区清零 */
    memset(p2, 0xCC, sizeof(p2));
    tw_mk_clean(p0, p2, 3ull);

    /* 2.1 结构字段回读：与构造时给的参数一致 */
    memset(&v0, 0, sizeof(v0));
    v0.struct_size = (uint32_t)sizeof(v0);
    memset(&v2, 0, sizeof(v2));
    v2.struct_size = (uint32_t)sizeof(v2);
    vcheck(stfs_volhead_verify(p0, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v0) ==
               STFS_OK,
           "主本：verify ⇒ OK");
    vcheck(stfs_volhead_verify(p2, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_COPY_LBA, &v2) ==
               STFS_OK,
           "副本：verify ⇒ OK");
    vcheck(v0.version == STFS_VOLHEAD_VERSION, "回读 version = 3");
    vcheck(v0.self_lba == STFS_VOLHEAD_PRIMARY_LBA, "回读 self_lba(主) = 0");
    vcheck(v2.self_lba == STFS_VOLHEAD_COPY_LBA, "回读 self_lba(副) = 2");
    vcheck(v0.bytes_per_sector == 512u, "回读 bps = 512");
    vcheck(v0.cluster_size == 4096u, "回读 cluster_size = 4096");
    vcheck(v0.total_sectors == 1048576ull, "回读 total_sectors");
    vcheck(v0.ledger_primary_lba == (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA, "回读主总账 LBA（布局常量）");
    vcheck(v0.ledger_sectors == STFS_LAYOUT_LEDGER_SECTORS, "回读总账扇区数");
    vcheck(v0.boot_table_lba == STFS_LAYOUT_BOOT_TABLE_LBA, "回读引导表 LBA");
    vcheck(v0.event_log_lba == (uint64_t)STFS_LAYOUT_EVENT_LOG_LBA, "回读事件区 LBA");
    vcheck(v0.event_log_sectors == STFS_LAYOUT_EVENT_LOG_SECTORS, "回读事件区扇区数");
    vcheck(v0.head_generation == 3ull, "回读 head_generation");
    vcheck(v0.format_tool_ver == STFS_VOLHEAD_FORMAT_TOOL_VER, "回读 format_tool_ver");
    vcheck(memcmp(v0.volume_uuid, v2.volume_uuid, STFS_VOLHEAD_UUID_BYTES) == 0,
           "主副 uuid 逐字节相同");
    vcheck(v0.compat_bits == 0ull && v0.ro_compat_bits == 0ull && v0.incompat_bits == 0ull,
           "干净 v3 的三组特性位全 0");

    /* 2.2 字节面判据（不靠解析函数自说：直接读字节） */
    vcheck(memcmp(p0, k_magic, sizeof(k_magic)) == 0, "偏移 0 是 STFSHEAD");
    vcheck(tw32(p0 + STFS_VOLHEAD_OFF_STRUCT_SIZE) == STFS_VOLHEAD_STRUCT_SIZE, "struct_size=512");
    vcheck(tw32(p0 + STFS_VOLHEAD_OFF_TAIL_TAG) == STFS_VOLHEAD_TAIL_TAG, "tail_tag = 'STFS'");
    vcheck(p0[STFS_VOLHEAD_OFF_TAIL_TAG] == (uint8_t)'S' && p0[STFS_VOLHEAD_OFF_TAIL_TAG + 1u] == (uint8_t)'T' &&
               p0[STFS_VOLHEAD_OFF_TAIL_TAG + 2u] == (uint8_t)'F' && p0[STFS_VOLHEAD_OFF_TAIL_TAG + 3u] == (uint8_t)'S',
           "tail_tag 逐字节 = S,T,F,S");
    vcheck(p0[0x1FE] == (uint8_t)'F' && p0[0x1FF] == (uint8_t)'S',
           "末两字节恒为 'F','S'（永不为 55 AA）");
    vcheck(!(p0[0] == 0xEBu || p0[0] == 0xE9u || p0[0] == 0x90u), "偏移 0 不是 x86 跳转");
    for (i = STFS_VOLHEAD_OFF_RESERVED0; i < STFS_VOLHEAD_OFF_RESERVED0 + 4u; i++) {
        if (p0[i] != 0u) {
            break;
        }
    }
    vcheck(i == STFS_VOLHEAD_OFF_RESERVED0 + 4u, "reserved0 必须全 0");
    for (i = STFS_VOLHEAD_OFF_RESERVED; i < STFS_VOLHEAD_OFF_RESERVED + STFS_VOLHEAD_RESERVED_BYTES; i++) {
        if (p0[i] != 0u) {
            break;
        }
    }
    vcheck(i == STFS_VOLHEAD_OFF_RESERVED + STFS_VOLHEAD_RESERVED_BYTES, "reserved[296] 必须全 0");
    vcheck(tw32(p0 + STFS_VOLHEAD_OFF_FLAGS) == 0u, "flags 必须 0");

    /* 2.3 两份副本除 self_lba 与 tail_crc 外逐字节相同（写读回环的"逐字节"那一半） */
    {
        int same = 1;

        for (i = 0u; i < STFS_VOLHEAD_STRUCT_SIZE; i++) {
            if (i >= STFS_VOLHEAD_OFF_SELF_LBA && i < STFS_VOLHEAD_OFF_BYTES_PER_SECTOR) {
                continue;
            }
            if (i >= STFS_VOLHEAD_OFF_TAIL_CRC32C && i < STFS_VOLHEAD_OFF_TAIL_TAG) {
                continue;
            }
            if (p0[i] != p2[i]) {
                same = 0;
                break;
            }
        }
        vcheck(same != 0, "主副除 self_lba/tail_crc 外逐字节相同");
    }

    /* 2.4 重建 → 逐字节复现（确定性：同一参数两次构造必须一模一样） */
    {
        uint8_t q0[STFS_VOLHEAD_STRUCT_SIZE];
        uint8_t q2[STFS_VOLHEAD_STRUCT_SIZE];

        tw_mk_clean(q0, q2, 3ull);
        vcheck(memcmp(p0, q0, STFS_VOLHEAD_STRUCT_SIZE) == 0, "同参数重建字节完全相同（主本）");
        vcheck(memcmp(p2, q2, STFS_VOLHEAD_STRUCT_SIZE) == 0, "同参数重建字节完全相同（副本）");
    }
}

/* ------------------------------------------------------------------ ③ 有牙：逐字节翻转 */
static void tw_teeth(void)
{
    uint8_t p0[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t p2[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t m[STFS_VOLHEAD_STRUCT_SIZE];
    stfs_volhead_t v;
    uint32_t i;
    uint32_t bad_identity = 0u;
    uint32_t bad_tail = 0u;

    printf("    [3] 有牙：逐字节翻转受保护区间 ⇒ 必红\n");

    /* 3.1 身份区 [0x000,0x02C)：任一变 ⇒ 不得给出 V3 */
    for (i = STFS_VOLHEAD_HEAD_CRC_FIRST; i < STFS_VOLHEAD_HEAD_CRC_END; i++) {
        tw_mk_clean(p0, p2, 1ull);
        memcpy(m, p0, sizeof(m));
        m[i] ^= 0x01u;
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        /* 单扇区判据：身份区任一字节变 ⇒ 这一份**不得**被认成干净 v3。
         * （不要用 decide：副本仍合法时 decide 会按 §3.5 走 degraded，那是对的 —— 见 4.2） */
        (void)stfs_volhead_verify(m, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v);
        if (v.verdict == STFS_VH_CLASS_V3) {
            bad_identity++;
        }
    }
    vcheck(bad_identity == 0u, "身份区 [0x000,0x02C) 任一字节翻转 ⇒ 不得判 V3");

    /* 3.2 其余区 [0x030,0x1F8)（含全部 reserved）：必须是 tail CRC 红 */
    for (i = STFS_VOLHEAD_TAIL_CRC_FIRST; i < STFS_VOLHEAD_TAIL_CRC_END; i++) {
        tw_mk_clean(p0, p2, 1ull);
        memcpy(m, p0, sizeof(m));
        m[i] ^= 0x01u;
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_verify(m, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v);
        if (v.verdict != STFS_VH_CLASS_CORRUPT || (v.detail & STFS_VH_DETAIL_CRC_TAIL) == 0u) {
            bad_tail++;
        }
    }
    vcheck(bad_tail == 0u, "tail 区 [0x030,0x1F8) 任一字节翻转 ⇒ tail CRC 必红");

    /* 3.3 tail_tag 与 tail_crc 自身 */
    {
        int tag_red = 1;

        for (i = STFS_VOLHEAD_OFF_TAIL_TAG; i < STFS_VOLHEAD_STRUCT_SIZE; i++) {
            tw_mk_clean(p0, p2, 1ull);
            memcpy(m, p0, sizeof(m));
            m[i] ^= 0x01u;
            memset(&v, 0, sizeof(v));
            v.struct_size = (uint32_t)sizeof(v);
            (void)stfs_volhead_verify(m, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v);
            if (v.verdict != STFS_VH_CLASS_CORRUPT) {
                tag_red = 0;
            }
        }
        vcheck(tag_red != 0, "tail_tag / tail_crc 字段任一字节翻转 ⇒ CORRUPT");
    }

    /* 3.4 reserved 写非零（并重算 CRC —— 证明"显式禁零"这一条独立有牙） */
    tw_mk_clean(p0, p2, 1ull);
    memcpy(m, p0, sizeof(m));
    m[STFS_VOLHEAD_OFF_RESERVED + 17u] = 0x01u;
    tw_recompute(m);
    memset(&v, 0, sizeof(v));
    v.struct_size = (uint32_t)sizeof(v);
    (void)stfs_volhead_verify(m, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v);
    vcheck(v.verdict == STFS_VH_CLASS_CORRUPT && (v.detail & STFS_VH_DETAIL_RESERVED_NONZERO) != 0u,
           "reserved 写非零（即使 CRC 重算对）⇒ CORRUPT + RESERVED_NONZERO");

    /* 3.5 reserved0 / flags 同样有牙 */
    tw_mk_clean(p0, p2, 1ull);
    memcpy(m, p0, sizeof(m));
    m[STFS_VOLHEAD_OFF_RESERVED0] = 0x01u;
    tw_recompute(m);
    memset(&v, 0, sizeof(v));
    v.struct_size = (uint32_t)sizeof(v);
    (void)stfs_volhead_verify(m, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v);
    vcheck((v.detail & STFS_VH_DETAIL_RESERVED_NONZERO) != 0u, "reserved0 非零 ⇒ 必红");
    {
        uint8_t f[STFS_VOLHEAD_STRUCT_SIZE];

        tw_mk_clean(p0, p2, 1ull);
        memcpy(f, p0, sizeof(f));
        tw_wr32(f + STFS_VOLHEAD_OFF_FLAGS, 1u);
        tw_recompute(f);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_verify(f, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v);
        vcheck((v.detail & STFS_VH_DETAIL_RESERVED_NONZERO) != 0u, "flags 非 0 ⇒ 必红");
    }

    /* 3.6 几何不变量（bps 513 / cluster 3000 / total 0）⇒ CORRUPT，且 detail 指明几何 */
    {
        uint8_t g[STFS_VOLHEAD_STRUCT_SIZE];

        tw_mk_clean(p0, p2, 1ull);
        memcpy(g, p0, sizeof(g));
        tw_wr32(g + STFS_VOLHEAD_OFF_CLUSTER_SIZE, 3000u);
        tw_recompute(g);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_verify(g, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v);
        vcheck((v.detail & STFS_VH_DETAIL_GEOMETRY) != 0u, "cluster=3000 ⇒ GEOMETRY");

        tw_mk_clean(p0, p2, 1ull);
        memcpy(g, p0, sizeof(g));
        tw_wr32(g + STFS_VOLHEAD_OFF_BYTES_PER_SECTOR, 513u);
        tw_recompute(g);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_verify(g, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v);
        vcheck((v.detail & STFS_VH_DETAIL_GEOMETRY) != 0u, "bps=513 ⇒ GEOMETRY");

        tw_mk_clean(p0, p2, 1ull);
        memcpy(g, p0, sizeof(g));
        tw_wr64(g + STFS_VOLHEAD_OFF_TOTAL_SECTORS, 0ull);
        tw_recompute(g);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_verify(g, STFS_VOLHEAD_STRUCT_SIZE, STFS_VOLHEAD_PRIMARY_LBA, &v);
        vcheck((v.detail & STFS_VH_DETAIL_GEOMETRY) != 0u, "total_sectors=0 ⇒ GEOMETRY");
    }

    /* 3.7 构造入参的 fail-closed（不静默夹取） */
    {
        stfs_volhead_params_t p;
        uint8_t out[STFS_VOLHEAD_STRUCT_SIZE];

        memset(&p, 0, sizeof(p));
        p.struct_size = (uint32_t)sizeof(p);
        p.bytes_per_sector = 512u;
        p.cluster_size = 3000u;
        p.total_sectors = 4096ull;
        vcheck(stfs_volhead_build(out, &p) == STFS_ERR_INVALID_ARG, "构造：cluster=3000 ⇒ INVALID_ARG");
        p.cluster_size = 4096u;
        p.total_sectors = 0ull;
        vcheck(stfs_volhead_build(out, &p) == STFS_ERR_INVALID_ARG, "构造：total_sectors=0 ⇒ INVALID_ARG");
        p.total_sectors = 4096ull;
        p.self_lba = 7u;
        vcheck(stfs_volhead_build(out, &p) == STFS_ERR_INVALID_ARG, "构造：self_lba=7 ⇒ INVALID_ARG");
        vcheck(stfs_volhead_build(NULL, &p) == STFS_ERR_INVALID_ARG, "构造：out=NULL ⇒ INVALID_ARG");
    }
}

/* ------------------------------------------------------------------ ④ 主副比较（VOLHEAD §3.5） */
static void tw_primary_copy(void)
{
    uint8_t p0[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t p2[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t z[STFS_VOLHEAD_STRUCT_SIZE];

    printf("    [4] 主副比较：差 1 取高者 / 差 2 拒绝 / 互换与 uuid 不符 ⇒ CORRUPT\n");

    /* 4.1 两份都合法且一致 ⇒ V3、用主本、不 degraded */
    {
        stfs_volhead_t v;

        tw_mk_clean(p0, p2, 5ull);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(p0, STFS_VOLHEAD_STRUCT_SIZE, p2, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict == STFS_VH_CLASS_V3 && v.primary_used == 1u && v.degraded == 0u,
               "两份一致 ⇒ V3 + 用主本 + 不降级");
    }

    /* 4.2 副本缺失（全零）⇒ 用主本 + degraded（只读） */
    {
        stfs_volhead_t v;

        memset(z, 0, sizeof(z));
        tw_mk_clean(p0, p2, 5ull);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(p0, STFS_VOLHEAD_STRUCT_SIZE, z, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict == STFS_VH_CLASS_V3 && v.degraded == 1u, "副本缺失 ⇒ 用主本 + degraded");
    }

    /* 4.3 副本 generation = 主 + 1（写中断窗口）⇒ 取高者 + degraded */
    {
        stfs_volhead_t v;

        tw_mk_clean(p0, p2, 5ull);
        tw_wr64(p2 + STFS_VOLHEAD_OFF_HEAD_GENERATION, 6ull);
        tw_recompute(p2);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(p0, STFS_VOLHEAD_STRUCT_SIZE, p2, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict == STFS_VH_CLASS_V3 && v.degraded == 1u && v.primary_used == 0u &&
                   v.head_generation == 6ull,
               "差 1 ⇒ 取高者（副本）+ degraded");
    }

    /* 4.4 副本 generation = 主 + 2 ⇒ CORRUPT（拒绝选边） */
    {
        stfs_volhead_t v;

        tw_mk_clean(p0, p2, 5ull);
        tw_wr64(p2 + STFS_VOLHEAD_OFF_HEAD_GENERATION, 7ull);
        tw_recompute(p2);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(p0, STFS_VOLHEAD_STRUCT_SIZE, p2, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict == STFS_VH_CLASS_CORRUPT && (v.detail & STFS_VH_DETAIL_GENERATION) != 0u,
               "差 2 ⇒ CORRUPT（不静默选边）");
    }

    /* 4.5 uuid 不符（同 generation）⇒ CORRUPT */
    {
        stfs_volhead_t v;

        tw_mk_clean(p0, p2, 5ull);
        p2[STFS_VOLHEAD_OFF_VOLUME_UUID] ^= 0xFFu;
        tw_recompute(p2);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(p0, STFS_VOLHEAD_STRUCT_SIZE, p2, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict == STFS_VH_CLASS_CORRUPT && (v.detail & STFS_VH_DETAIL_UUID_MISMATCH) != 0u,
               "uuid 不符 ⇒ CORRUPT + UUID_MISMATCH");
    }

    /* 4.6 主副互换（self_lba 不符）⇒ 两份都 CORRUPT ⇒ CORRUPT */
    {
        uint8_t s0[STFS_VOLHEAD_STRUCT_SIZE];
        uint8_t s2[STFS_VOLHEAD_STRUCT_SIZE];
        stfs_volhead_t v;

        tw_mk_clean(p0, p2, 5ull);
        memcpy(s0, p2, sizeof(s0));
        memcpy(s2, p0, sizeof(s2));
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(s0, STFS_VOLHEAD_STRUCT_SIZE, s2, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict == STFS_VH_CLASS_CORRUPT, "主副互换 ⇒ CORRUPT（self_lba 生效）");
    }

    /* 4.7 混代：LBA0 是 v3、LBA2 是 v2 总账 ⇒ CORRUPT（不静默选边） */
    {
        uint8_t l0[STFS_VOLHEAD_STRUCT_SIZE];
        uint8_t l2[STFS_VOLHEAD_STRUCT_SIZE];
        stfs_volhead_t v;

        tw_mk_clean(p0, p2, 5ull);
        memset(l0, 0, sizeof(l0));
        memset(l2, 0, sizeof(l2));
        memcpy(l2, "STFSLDG1", 8u);
        tw_wr32(l2 + 8, 128u);
        tw_wr32(l2 + 12, 2u);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(p0, STFS_VOLHEAD_STRUCT_SIZE, l2, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict == STFS_VH_CLASS_CORRUPT && (v.detail & STFS_VH_DETAIL_MIXED_GENERATION) != 0u,
               "混代（0=v3 / 1024=v2）⇒ CORRUPT");
        (void)l0;
    }

    /* 4.8 有意不对称：主侧是旧 v2 BPB（无总账魔数）、副侧是合法 v3 ⇒ 按缺一侧降级（V3 +
     *     degraded + 只读），不靠 BPB 形状判混代（R-05 已删除首扇区 BPB 归类）。 */
    {
        uint8_t b0[STFS_VOLHEAD_STRUCT_SIZE];
        uint8_t b2[STFS_VOLHEAD_STRUCT_SIZE];
        stfs_volhead_t v;

        tw_mk_clean(p0, p2, 5ull);
        tw_mk_bpb_only(b0, b2);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        (void)stfs_volhead_decide(b0, STFS_VOLHEAD_STRUCT_SIZE, p2, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict == STFS_VH_CLASS_V3 && v.degraded == 1u && v.primary_used == 0u &&
                   (v.detail & STFS_VH_DETAIL_DEGRADED) != 0u,
               "主旧 v2 BPB + 副 v3 ⇒ V3 degraded + 用副本（不靠 BPB 认混代）");
    }

    /* 4.9 反向对照：主 v3 + 副旧 v2 BPB（无总账魔数）⇒ 同样降级 + 用主本（非零 BPB 字节不误判混代） */
    {
        uint8_t b0[STFS_VOLHEAD_STRUCT_SIZE];
        uint8_t b2[STFS_VOLHEAD_STRUCT_SIZE];
        stfs_volhead_t v;

        tw_mk_clean(p0, p2, 5ull);
        tw_mk_bpb_only(b0, b2);
        memset(&v, 0, sizeof(v));
        v.struct_size = (uint32_t)sizeof(v);
        /* H-25 P2：副本必须传非零 BPB 首扇区 b0（tw_mk_bpb_only 把 b2 清零了；传 b2 只测到"副本全零"）。 */
        (void)stfs_volhead_decide(p0, STFS_VOLHEAD_STRUCT_SIZE, b0, STFS_VOLHEAD_STRUCT_SIZE, &v);
        vcheck(v.verdict == STFS_VH_CLASS_V3 && v.degraded == 1u && v.primary_used == 1u,
               "主 v3 + 副非零旧 v2 BPB（无总账）⇒ V3 degraded + 用主本");
    }
}

/* ------------------------------------------------------------------ ⑤ 迁移入口占位 + 三端翻译 */
static void tw_migrate_and_translation(void)
{
    uint8_t s0[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t s2[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t o0[STFS_VOLHEAD_STRUCT_SIZE];
    uint8_t o2[STFS_VOLHEAD_STRUCT_SIZE];
    stfs_volhead_migrate_result_t r;

    printf("    [5] 迁移入口占位（本版未实现）+ 三端翻译表的输入\n");
    tw_mk_legacy(s0, s2, 128u);
    memset(o0, 0xEE, sizeof(o0));
    memset(o2, 0xEE, sizeof(o2));
    memset(&r, 0, sizeof(r));
    r.struct_size = (uint32_t)sizeof(r);
    vcheck(stfs_volhead_migrate_legacy(s0, STFS_VOLHEAD_STRUCT_SIZE, s2, STFS_VOLHEAD_STRUCT_SIZE,
                                       o0, o2, &r) == STFS_ERR_NOT_SUPPORTED,
           "迁移入口：本版恒 NOT_SUPPORTED");
    vcheck(r.refusal == STFS_VOLHEAD_MIGRATE_NOT_IMPLEMENTED, "迁移入口：refusal = NOT_IMPLEMENTED");
    vcheck(r.legacy_version == 2u, "迁移入口：能如实报旧卷版本（2）");
    vcheck(o0[0] == 0xEEu && o2[0] == 0xEEu, "迁移入口：未实现**不写**输出扇区（不留半成品）");
    tw_mk_legacy(s0, s2, 36u);
    memset(&r, 0, sizeof(r));
    r.struct_size = (uint32_t)sizeof(r);
    (void)stfs_volhead_migrate_legacy(s0, STFS_VOLHEAD_STRUCT_SIZE, s2, STFS_VOLHEAD_STRUCT_SIZE,
                                      NULL, NULL, &r);
    vcheck(r.legacy_version == 1u, "迁移入口：v1 卷报 1");

    /* 三端翻译表的**输入**：拒绝类必须是这三个之一（三端各翻成自己的码；
     * 具体翻译在 windows-driver / linux-driver / B0 的用例里，见 landing 文档 §4） */
    {
        uint32_t refusal_classes[3];

        refusal_classes[0] = STFS_VH_CLASS_LEGACY;
        refusal_classes[1] = STFS_VH_CLASS_REFUSED_VERSION;
        refusal_classes[2] = STFS_VH_CLASS_REFUSED_FEATURE;
        vcheck(refusal_classes[0] != refusal_classes[1] && refusal_classes[1] != refusal_classes[2] &&
                   refusal_classes[0] != refusal_classes[2],
               "三个拒绝类互不相同（可分辨 ⇒ 三端能各自翻译）");
    }
}

extern int stfs_test_volhead_run(int *out_checks);

int stfs_test_volhead_run(int *out_checks)
{
    g_checks = 0;
    g_fails = 0;
    g_case_no = 0u;
    tw_seven_cells();
    tw_roundtrip();
    tw_teeth();
    tw_primary_copy();
    tw_migrate_and_translation();
    printf("      卷头 v3：7 格判定 %llu 格、检查 %d 项、失败 %d 项\n",
           (unsigned long long)g_case_no, g_checks, g_fails);
    if (out_checks != NULL) {
        *out_checks = g_checks;
    }
    return g_fails;
}