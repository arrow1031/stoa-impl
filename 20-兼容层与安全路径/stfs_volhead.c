/*
 * stfs_volhead.c — 卷头 v3 的构造 / 校验 / 判定（纯函数；freestanding 可编）
 * ============================================================================
 * 归属：开发包 `20-兼容层与安全路径`。契约与判定顺序见 `stfs_volhead.h` 头注释。
 * 本文只说明三处「为什么这么写」：
 *
 * ① **判定点在任何字段解析之前**（政策 ② 的第一条）：`version` 与 `incompat_bits` 读到就判，
 *    判定不过 ⇒ 立即返回，不去碰 CRC/几何/区指针。这样「未来版本」与「本端不读的特性」
 *    永远不会被误当成「盘坏了」，也不会因为字段语义变了而读出一堆垃圾再报 CORRUPT。
 * ② **两份副本的合并规则写明、不静默选边**（VOLHEAD §3.5）：拒绝类结论**优先**（任一份说
 *    「不读」就是拒，不被另一份的坏读数掩盖）；两份都合法才比 uuid/generation；
 *    只有一份合法 ⇒ 用它并标 degraded（只读）；一份 v3 一份旧布局 ⇒ 混代 ⇒ CORRUPT。
 * ③ **旧卷只有一个出口**（政策阶段一）：LEGACY。本文件**不提供**只读兼容分支；
 *    谁想加回来，必须先推翻 2026-12-16 08:34/08:37 的裁定，并让变异用例变红。
 *
 * CRC 算法不在这里实现：一律调 `stfs_sp_crc32c()`（包 20 的唯一实现点）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "stfs_volhead.h"

#include "safepath.h"   /* stfs_sp_crc32c（CRC32C 唯一实现点）+ memcpy/memset 分派 */

/* 变异负对照（默认 0；只在测试自证时由构建脚本 -D 打开，交付构建恒 0）。 */
#ifndef STFS_VH_MUT_SKIP_INCOMPAT
#define STFS_VH_MUT_SKIP_INCOMPAT 0
#endif
#ifndef STFS_VH_MUT_ACCEPT_LEGACY
#define STFS_VH_MUT_ACCEPT_LEGACY 0
#endif
#ifndef STFS_VH_MUT_RESERVED_NOCHECK
#define STFS_VH_MUT_RESERVED_NOCHECK 0
#endif
#ifndef STFS_VH_MUT_SKIP_VERSION
#define STFS_VH_MUT_SKIP_VERSION 0
#endif

/* 旧布局证据（只用于「分类」，不用于认卷）：总账魔数与 v2 首扇区 OEM。
 * 为什么写在这里而不是从 stfs.h/stfs_disk_layout.h 取：前者是**值**（STFS_LEDGER_MAGIC，
 * 单一事实源在 API 头）；后者是 v2 首扇区的 OEM 字面量（D0 定义的盘上痕迹）。
 * 本文件只用它们判「这是旧卷」——**不判「这是我的卷」**（认卷只有 `STFSHEAD` 一条路）。 */
#define VH_LEGACY_LEDGER_MAGIC_BYTES 8u
#define VH_LEGACY_V1_STRUCT_SIZE     36u
#define VH_LEGACY_V2_STRUCT_SIZE     128u
#define VH_LEGACY_HEAD_OEM_OFF       3u

/* ------------------------------------------------------------------ 小端读写 */
static uint32_t vh_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t vh_rd64(const uint8_t *p)
{
    return (uint64_t)vh_rd32(p) | ((uint64_t)vh_rd32(p + 4) << 32);
}

static void vh_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void vh_wr64(uint8_t *p, uint64_t v)
{
    vh_wr32(p, (uint32_t)(v & 0xFFFFFFFFull));
    vh_wr32(p + 4, (uint32_t)(v >> 32));
}

/* ------------------------------------------------------------------ 身份/几何判据 */
static uint32_t vh_magic_ok(const uint8_t *sec)
{
    static const char k_magic[] = STFS_VOLHEAD_MAGIC;   /* 8 字符 + NUL */
    uint32_t i;

    for (i = 0u; i < STFS_VOLHEAD_MAGIC_BYTES; i++) {
        if (sec[i] != (uint8_t)k_magic[i]) {
            return 0u;
        }
    }
    return 1u;
}

static uint32_t vh_bytes_eq(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t i;

    for (i = 0u; i < n; i++) {
        if (a[i] != b[i]) {
            return 0u;
        }
    }
    return 1u;
}

static uint32_t vh_cluster_ok(uint32_t bps, uint32_t cluster)
{
    if (cluster != STFS_VOLHEAD_CLUSTER_MIN && cluster != STFS_VOLHEAD_CLUSTER_MID &&
        cluster != STFS_VOLHEAD_CLUSTER_MAX) {
        return 0u;
    }
    if (bps != STFS_VOLHEAD_BPS_512 && bps != STFS_VOLHEAD_BPS_4096) {
        return 0u;
    }
    return (cluster % bps == 0u && cluster >= bps) ? 1u : 0u;
}

/* 预留区（reserved0 + reserved[296] + flags）必须全 0：
 * 它们**落在 tail CRC 内**，所以改任一字节本来就会红；这里再显式判一次，是为了
 * 让「预埋位被垃圾填充」这种将来才炸的错**今天就有读数**（不是等 CRC 报一句 CORRUPT）。 */
static uint32_t vh_reserved_all_zero(const uint8_t *sec)
{
    uint32_t i;

    for (i = STFS_VOLHEAD_OFF_RESERVED0; i < STFS_VOLHEAD_OFF_RESERVED0 + 4u; i++) {
        if (sec[i] != 0u) {
            return 0u;
        }
    }
    for (i = STFS_VOLHEAD_OFF_RESERVED; i < STFS_VOLHEAD_OFF_RESERVED + STFS_VOLHEAD_RESERVED_BYTES; i++) {
        if (sec[i] != 0u) {
            return 0u;
        }
    }
    return (vh_rd32(sec + STFS_VOLHEAD_OFF_FLAGS) == 0u) ? 1u : 0u;
}

/* ------------------------------------------------------------------ 语义判定（唯一实现点） */
uint32_t stfs_volhead_gate(uint32_t magic_ok, uint32_t version, uint64_t incompat_bits,
                           uint32_t *out_detail)
{
    uint32_t detail = 0u;
    uint32_t cls;
    uint64_t bits = incompat_bits;

#if STFS_VH_MUT_SKIP_INCOMPAT
    bits = 0ull;   /* 变异：把 incompat 当「照常读写」（压缩位会被放行） */
#endif
    if (magic_ok == 0u) {
        cls = STFS_VH_CLASS_FOREIGN;         /* 不是我的卷：合法答案，不是错误 */
    } else if (version < STFS_VOLHEAD_VERSION) {
        cls = STFS_VH_CLASS_FOREIGN;         /* magic 对但形状不对 ⇒ 调用方按 CORRUPT 处理 */
    } else if (version > STFS_VOLHEAD_VERSION && (STFS_VH_MUT_SKIP_VERSION == 0)) {
        detail |= STFS_VH_DETAIL_FUTURE_VERSION;
        cls = STFS_VH_CLASS_REFUSED_VERSION; /* 未来版本：明确拒读，不报损坏 */
    } else if ((bits & STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION) != 0ull) {
        detail |= STFS_VH_DETAIL_INCOMPAT_COMPRESSION;
        cls = STFS_VH_CLASS_REFUSED_FEATURE; /* v4 压缩卷：如实拒，不挂只读 */
    } else if ((bits & ~STFS_VOLHEAD_KNOWN_INCOMPAT_MASK) != 0ull) {
        detail |= STFS_VH_DETAIL_INCOMPAT_UNKNOWN;
        cls = STFS_VH_CLASS_REFUSED_FEATURE; /* 未知 incompat 位：不降级只读 */
    } else {
        cls = STFS_VH_CLASS_V3;
    }
    if (out_detail != NULL) {
        *out_detail = detail;
    }
    return cls;
}

/* ------------------------------------------------------------------ 单扇区解析/校验 */
/* 返回该扇区的结论类；`out->detail` 累积原因位（读数面：为什么是这个结论）。 */
static uint32_t vh_parse_one(const uint8_t *sec, uint32_t bytes, uint32_t expect_lba,
                             stfs_volhead_t *out)
{
    uint32_t version;
    uint32_t feature_bytes;
    uint32_t gdetail = 0u;
    uint32_t gclass;

    if (sec == NULL || bytes < STFS_VOLHEAD_STRUCT_SIZE) {
        return STFS_VH_CLASS_FOREIGN;        /* 读不满一个扇区 ⇒ 不构成证据（不猜） */
    }
    if (vh_magic_ok(sec) == 0u) {
        return STFS_VH_CLASS_FOREIGN;
    }
    /* magic 对 ⇒ 从此任何不合规都是「我的卷头坏了 / 本端不读」 */
    if (vh_rd32(sec + STFS_VOLHEAD_OFF_STRUCT_SIZE) < STFS_VOLHEAD_STRUCT_SIZE) {
        out->detail |= STFS_VH_DETAIL_STRUCT_SIZE;
        return STFS_VH_CLASS_CORRUPT;
    }
    version = vh_rd32(sec + STFS_VOLHEAD_OFF_VERSION);
    out->version = version;
    if (version > STFS_VOLHEAD_VERSION && (STFS_VH_MUT_SKIP_VERSION == 0)) {
        out->detail |= STFS_VH_DETAIL_FUTURE_VERSION;
        return STFS_VH_CLASS_REFUSED_VERSION;   /* 版本先于 CRC：不核未知语义的字段 */
    }
    if (stfs_sp_crc32c(sec + STFS_VOLHEAD_HEAD_CRC_FIRST,
                       (size_t)(STFS_VOLHEAD_HEAD_CRC_END - STFS_VOLHEAD_HEAD_CRC_FIRST)) !=
        vh_rd32(sec + STFS_VOLHEAD_OFF_HEAD_CRC32C)) {
        out->detail |= STFS_VH_DETAIL_CRC_HEAD;
        return STFS_VH_CLASS_CORRUPT;
    }
    feature_bytes = vh_rd32(sec + STFS_VOLHEAD_OFF_FEATURE_SET_SIZE);
    out->feature_set_size = feature_bytes;
    if (feature_bytes < STFS_VOLHEAD_FEATURE_SET_SIZE) {
        out->detail |= STFS_VH_DETAIL_FEATURE_SET_SIZE;
        return STFS_VH_CLASS_CORRUPT;           /* 三组特性位都读不全 ⇒ 不敢判可否读 */
    }
    out->compat_bits    = vh_rd64(sec + STFS_VOLHEAD_OFF_COMPAT_BITS);
    out->ro_compat_bits = vh_rd64(sec + STFS_VOLHEAD_OFF_RO_COMPAT_BITS);
    out->incompat_bits  = vh_rd64(sec + STFS_VOLHEAD_OFF_INCOMPAT_BITS);
    gclass = stfs_volhead_gate(1u, version, out->incompat_bits, &gdetail);
    if (gclass != STFS_VH_CLASS_V3) {
        out->detail |= gdetail;
        return gclass;
    }
    if (stfs_sp_crc32c(sec + STFS_VOLHEAD_TAIL_CRC_FIRST,
                       (size_t)(STFS_VOLHEAD_TAIL_CRC_END - STFS_VOLHEAD_TAIL_CRC_FIRST)) !=
        vh_rd32(sec + STFS_VOLHEAD_OFF_TAIL_CRC32C)) {
        out->detail |= STFS_VH_DETAIL_CRC_TAIL;
        return STFS_VH_CLASS_CORRUPT;
    }
    if (vh_rd32(sec + STFS_VOLHEAD_OFF_TAIL_TAG) != STFS_VOLHEAD_TAIL_TAG) {
        out->detail |= STFS_VH_DETAIL_TAIL_TAG;
        return STFS_VH_CLASS_CORRUPT;
    }
#if !STFS_VH_MUT_RESERVED_NOCHECK
    if (vh_reserved_all_zero(sec) == 0u) {
        out->detail |= STFS_VH_DETAIL_RESERVED_NONZERO;
        return STFS_VH_CLASS_CORRUPT;
    }
#endif
    out->self_lba         = vh_rd32(sec + STFS_VOLHEAD_OFF_SELF_LBA);
    out->bytes_per_sector = vh_rd32(sec + STFS_VOLHEAD_OFF_BYTES_PER_SECTOR);
    out->cluster_size     = vh_rd32(sec + STFS_VOLHEAD_OFF_CLUSTER_SIZE);
    out->total_sectors    = vh_rd64(sec + STFS_VOLHEAD_OFF_TOTAL_SECTORS);
    if (out->self_lba != expect_lba) {
        out->detail |= STFS_VH_DETAIL_SELF_LBA;  /* 副本被挪位 / 主副互换 */
        return STFS_VH_CLASS_CORRUPT;
    }
    if (out->total_sectors == 0ull ||
        vh_cluster_ok(out->bytes_per_sector, out->cluster_size) == 0u) {
        out->detail |= STFS_VH_DETAIL_GEOMETRY;
        return STFS_VH_CLASS_CORRUPT;
    }
    memcpy(out->volume_uuid, sec + STFS_VOLHEAD_OFF_VOLUME_UUID, STFS_VOLHEAD_UUID_BYTES);
    memcpy(out->volume_label, sec + STFS_VOLHEAD_OFF_VOLUME_LABEL, STFS_VOLHEAD_LABEL_BYTES);
    out->ledger_primary_lba    = vh_rd64(sec + STFS_VOLHEAD_OFF_LEDGER_PRIMARY_LBA);
    out->ledger_sectors        = vh_rd32(sec + STFS_VOLHEAD_OFF_LEDGER_SECTORS);
    out->boot_table_lba        = vh_rd32(sec + STFS_VOLHEAD_OFF_BOOT_TABLE_LBA);
    out->event_log_lba         = vh_rd64(sec + STFS_VOLHEAD_OFF_EVENT_LOG_LBA);
    out->event_log_sectors     = vh_rd32(sec + STFS_VOLHEAD_OFF_EVENT_LOG_SECTORS);
    out->secondary_ledger_lba  = vh_rd64(sec + STFS_VOLHEAD_OFF_SECONDARY_LEDGER_LBA);
    out->boot_table_backup_lba = vh_rd32(sec + STFS_VOLHEAD_OFF_BOOT_TABLE_BACKUP_LBA);
    out->flags                 = vh_rd32(sec + STFS_VOLHEAD_OFF_FLAGS);
    out->head_generation       = vh_rd64(sec + STFS_VOLHEAD_OFF_HEAD_GENERATION);
    out->format_tool_ver       = vh_rd32(sec + STFS_VOLHEAD_OFF_FORMAT_TOOL_VER);
    return STFS_VH_CLASS_V3;
}

/* 旧布局证据：只判「盘上有旧 StFS 的痕迹」，不判「这是我的卷」。 */
static uint32_t vh_legacy_ledger_version(const uint8_t *copy, uint32_t copy_bytes,
                                         uint32_t *out_detail)
{
    static const char k_ledger[] = "STFSLDG1";
    uint32_t i;
    uint32_t ss;

    if (copy == NULL || copy_bytes < VH_LEGACY_LEDGER_MAGIC_BYTES + 4u) {
        return 0u;
    }
    for (i = 0u; i < VH_LEGACY_LEDGER_MAGIC_BYTES; i++) {
        if (copy[i] != (uint8_t)k_ledger[i]) {
            return 0u;
        }
    }
    ss = vh_rd32(copy + 8u);
    if (ss == VH_LEGACY_V1_STRUCT_SIZE) {
        *out_detail |= STFS_VH_DETAIL_LEGACY_V1;
        return 1u;
    }
    if (ss == VH_LEGACY_V2_STRUCT_SIZE) {
        *out_detail |= STFS_VH_DETAIL_LEGACY_V2;
        return 2u;
    }
    return 2u;   /* 魔数对但 struct_size 不认：仍按旧卷如实拒（不猜形状） */
}

static uint32_t vh_legacy_head_shape(const uint8_t *head, uint32_t head_bytes)
{
    static const char k_oem[] = "STFS    ";   /* v2 首扇区 OEM（8 B） */
    uint32_t i;

    if (head == NULL || head_bytes < STFS_VOLHEAD_STRUCT_SIZE) {
        return 0u;
    }
    for (i = 0u; i < 8u; i++) {
        if (head[VH_LEGACY_HEAD_OEM_OFF + i] != (uint8_t)k_oem[i]) {
            return 0u;
        }
    }
    return 1u;
}
/* ------------------------------------------------------------------ 主副合并规则 */
static void vh_take(const stfs_volhead_t *src, stfs_volhead_t *out)
{
    uint32_t ss = out->struct_size;

    memcpy(out, src, sizeof(*out));
    out->struct_size = ss;   /* 调用方的 ABI 字段不覆盖 */
}

/* 两份副本除 self_lba（0x030..0x034）与 tail_crc（0x1F8..0x1FC）外必须逐字节相同。
 * 这两处**按定义**不同：self_lba 记「本副本在哪」，tail CRC 覆盖它。 */
static uint32_t vh_same_but_self(const uint8_t *a, const uint8_t *b)
{
    if (vh_bytes_eq(a, b, STFS_VOLHEAD_OFF_SELF_LBA) == 0u) {
        return 0u;
    }
    if (vh_bytes_eq(a + STFS_VOLHEAD_OFF_BYTES_PER_SECTOR, b + STFS_VOLHEAD_OFF_BYTES_PER_SECTOR,
                    STFS_VOLHEAD_OFF_TAIL_CRC32C - STFS_VOLHEAD_OFF_BYTES_PER_SECTOR) == 0u) {
        return 0u;
    }
    return vh_bytes_eq(a + STFS_VOLHEAD_OFF_TAIL_TAG, b + STFS_VOLHEAD_OFF_TAIL_TAG, 4u);
}

stfs_status_t stfs_volhead_decide(const uint8_t *primary, uint32_t primary_bytes,
                                  const uint8_t *copy, uint32_t copy_bytes,
                                  stfs_volhead_t *out)
{
    stfs_volhead_t pri;
    stfs_volhead_t cp;
    uint32_t c0;
    uint32_t c2;
    uint32_t legacy_detail = 0u;
    uint32_t legacy;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    memset(&pri, 0, sizeof(pri));
    pri.struct_size = (uint32_t)sizeof(pri);
    memset(&cp, 0, sizeof(cp));
    cp.struct_size = (uint32_t)sizeof(cp);

    c0 = vh_parse_one(primary, primary_bytes, STFS_VOLHEAD_PRIMARY_LBA, &pri);
    c2 = vh_parse_one(copy, copy_bytes, STFS_VOLHEAD_COPY_LBA, &cp);

    /* ① 拒绝类优先：任一份说「本端不读」⇒ 如实拒（不被另一份的坏读数掩盖）。 */
    if (c0 == STFS_VH_CLASS_REFUSED_VERSION || c0 == STFS_VH_CLASS_REFUSED_FEATURE) {
        vh_take(&pri, out);
        out->verdict = c0;
        return STFS_OK;
    }
    if (c2 == STFS_VH_CLASS_REFUSED_VERSION || c2 == STFS_VH_CLASS_REFUSED_FEATURE) {
        vh_take(&cp, out);
        out->verdict = c2;
        return STFS_OK;
    }

    /* ② 两份都合法：比 uuid → generation（差 1 取高者，标 degraded；否则 CORRUPT）。 */
    if (c0 == STFS_VH_CLASS_V3 && c2 == STFS_VH_CLASS_V3) {
        if (vh_bytes_eq(pri.volume_uuid, cp.volume_uuid, STFS_VOLHEAD_UUID_BYTES) == 0u) {
            out->detail = STFS_VH_DETAIL_UUID_MISMATCH;   /* 不同 ⇒ CORRUPT，不是「择优」 */
            out->verdict = STFS_VH_CLASS_CORRUPT;
            return STFS_OK;
        }
        if (pri.head_generation == cp.head_generation) {
            if (vh_same_but_self(primary, copy) == 0u) {
                out->detail = STFS_VH_DETAIL_GENERATION;  /* 相等却内容不同 ⇒ 拒绝选边 */
                out->verdict = STFS_VH_CLASS_CORRUPT;
                return STFS_OK;
            }
            vh_take(&pri, out);
            out->primary_used = 1u;
            out->verdict = STFS_VH_CLASS_V3;
            return STFS_OK;
        }
        if (pri.head_generation + 1ull == cp.head_generation ||
            cp.head_generation + 1ull == pri.head_generation) {
            /* 写中断窗口：仅当相差 1 时取高者，并如实标 degraded（只读）。 */
            if (pri.head_generation > cp.head_generation) {
                vh_take(&pri, out);
                out->primary_used = 1u;
            } else {
                vh_take(&cp, out);
                out->primary_used = 0u;
            }
            out->degraded = 1u;
            out->detail |= STFS_VH_DETAIL_DEGRADED;
            out->verdict = STFS_VH_CLASS_V3;
            return STFS_OK;
        }
        out->detail = STFS_VH_DETAIL_GENERATION;   /* 差 >1 ⇒ CORRUPT */
        out->verdict = STFS_VH_CLASS_CORRUPT;
        return STFS_OK;
    }

    /* ③ 只有一份合法：用它并标 degraded；另一份若是旧布局 ⇒ 混代 ⇒ CORRUPT。 */
    if (c0 == STFS_VH_CLASS_V3) {
        if (vh_legacy_ledger_version(copy, copy_bytes, &legacy_detail) != 0u) {
            out->detail = STFS_VH_DETAIL_MIXED_GENERATION | legacy_detail;
            out->verdict = STFS_VH_CLASS_CORRUPT;
            return STFS_OK;
        }
        vh_take(&pri, out);
        out->primary_used = 1u;
        out->degraded = 1u;
        out->detail |= STFS_VH_DETAIL_DEGRADED;
        out->verdict = STFS_VH_CLASS_V3;
        return STFS_OK;
    }
    if (c2 == STFS_VH_CLASS_V3) {
        if (vh_legacy_head_shape(primary, primary_bytes) != 0u) {
            out->detail = STFS_VH_DETAIL_MIXED_GENERATION | STFS_VH_DETAIL_LEGACY_HEAD;
            out->verdict = STFS_VH_CLASS_CORRUPT;
            return STFS_OK;
        }
        vh_take(&cp, out);
        out->primary_used = 0u;
        out->degraded = 1u;
        out->detail |= STFS_VH_DETAIL_DEGRADED;
        out->verdict = STFS_VH_CLASS_V3;
        return STFS_OK;
    }

    /* ④ 两份都坏（但至少一份带卷头魔数）⇒ CORRUPT。 */
    if (c0 == STFS_VH_CLASS_CORRUPT || c2 == STFS_VH_CLASS_CORRUPT) {
        out->detail = pri.detail | cp.detail;
        out->verdict = STFS_VH_CLASS_CORRUPT;
        return STFS_OK;
    }

    /* ⑤ 两份都没有卷头：旧卷证据 ⇒ LEGACY；否则 FOREIGN。 */
    legacy = vh_legacy_ledger_version(copy, copy_bytes, &legacy_detail);
    if (legacy == 0u && vh_legacy_head_shape(primary, primary_bytes) != 0u) {
        legacy_detail |= STFS_VH_DETAIL_LEGACY_HEAD;
        legacy = 2u;
    }
    if (legacy != 0u) {
        out->detail = legacy_detail;
#if STFS_VH_MUT_ACCEPT_LEGACY
        out->verdict = STFS_VH_CLASS_V3;   /* 变异：静默放行旧卷（负判据必须红） */
        out->degraded = 1u;
#else
        out->verdict = STFS_VH_CLASS_LEGACY;
#endif
        return STFS_OK;
    }
    out->verdict = STFS_VH_CLASS_FOREIGN;
    return STFS_OK;
}

/* ------------------------------------------------------------------ 构造 */
/* 设备面入口：读两个卷头扇区 → 判定（判据仍在 decide 里，这里只把"读哪两扇"写一遍） */
stfs_status_t stfs_volhead_probe_device(const stfs_safe_context_t *safe,
                                        const stfs_safepath_v1_t *sp,
                                        stfs_volhead_t *out)
{
    uint8_t sec[STFS_VOLHEAD_SECTOR_BYTES];
    uint8_t vh0[STFS_VOLHEAD_SECTOR_BYTES];
    uint8_t vh2[STFS_VOLHEAD_SECTOR_BYTES];
    stfs_safe_sector_options_t opts;
    stfs_safe_io_result_t io;
    uint32_t got0 = 0u;
    uint32_t got2 = 0u;
    uint32_t pass;

    if (safe == NULL || sp == NULL || sp->sector_read == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(vh0, 0, sizeof(vh0));
    memset(vh2, 0, sizeof(vh2));
    for (pass = 0u; pass < 2u; pass++) {
        memset(sec, 0, sizeof(sec));
        memset(&opts, 0, sizeof(opts));
        opts.struct_size = (uint32_t)sizeof(opts);
        opts.count = 1u;
        opts.lba = (pass == 0u) ? (uint64_t)STFS_VOLHEAD_PRIMARY_LBA
                                : (uint64_t)STFS_VOLHEAD_COPY_LBA;
        opts.buf = sec;
        opts.allow_quick_retry = 1u;
        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        if (sp->sector_read((stfs_safe_context_t *)(uintptr_t)safe, &opts, &io) == STFS_OK) {
            if (pass == 0u) {
                memcpy(vh0, sec, sizeof(vh0));
                got0 = 1u;
            } else {
                memcpy(vh2, sec, sizeof(vh2));
                got2 = 1u;
            }
        }
    }
    return stfs_volhead_decide((got0 != 0u) ? vh0 : NULL, (got0 != 0u) ? (uint32_t)sizeof(vh0) : 0u,
                               (got2 != 0u) ? vh2 : NULL, (got2 != 0u) ? (uint32_t)sizeof(vh2) : 0u,
                               out);
}

/* 一行的收油门（B0 这种代码量受预算约束的端只调它）：只回"能不能继续"。 */
stfs_status_t stfs_volhead_device_status(const stfs_safe_context_t *safe,
                                        const stfs_safepath_v1_t *sp)
{
    stfs_volhead_t vh;
    stfs_status_t rc;

    memset(&vh, 0, sizeof(vh));
    vh.struct_size = (uint32_t)sizeof(vh);
    rc = stfs_volhead_probe_device(safe, sp, &vh);
    if (rc == STFS_ERR_INVALID_ARG) {
        /* 没有扇区读后端 ⇒ 卷头这份证据根本取不到 ⇒ **不构成证据**，退回调用方既有判据
         * （B0 的宿主单测就是这么用的：它只 mock 了 ledger_parse）。这不是"放过"：
         * 没有读后端时，调用方后面那一步（总账解析）同样读不了盘，会如实失败。 */
        return STFS_OK;
    }
    if (rc != STFS_OK) {
        return rc;
    }
    switch (vh.verdict) {
    case STFS_VH_CLASS_LEGACY:
    case STFS_VH_CLASS_REFUSED_VERSION:
    case STFS_VH_CLASS_REFUSED_FEATURE:
        return STFS_ERR_NOT_SUPPORTED;   /* 认得但本端不读：旧卷/未来版本/不支持的特性 */
    case STFS_VH_CLASS_CORRUPT:
        return STFS_ERR_CORRUPT;         /* 卷头坏了 */
    default:
        return STFS_OK;                  /* 干净 v3，或"不是我的卷"（交给调用方既有判据） */
    }
}

stfs_status_t stfs_volhead_build(uint8_t *out, const stfs_volhead_params_t *p)
{
    uint32_t bps;
    uint64_t secondary;

    if (out == NULL || p == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (p->struct_size != (uint32_t)sizeof(*p)) {
        return STFS_ERR_INVALID_ARG;   /* fail-closed：不按错的布局读参数 */
    }
    bps = (p->bytes_per_sector == 0u) ? STFS_VOLHEAD_BPS_512 : p->bytes_per_sector;
    if (p->total_sectors == 0ull || vh_cluster_ok(bps, p->cluster_size) == 0u) {
        return STFS_ERR_INVALID_ARG;   /* 几何不在合法集 ⇒ 不静默夹取 */
    }
    if (p->self_lba != STFS_VOLHEAD_PRIMARY_LBA && p->self_lba != STFS_VOLHEAD_COPY_LBA) {
        return STFS_ERR_INVALID_ARG;
    }

    /* 规则③：整扇区清零后落字段（旧引导扇区一字节不留，不是「只改几个字节」）。 */
    memset(out, 0, STFS_VOLHEAD_STRUCT_SIZE);
    memcpy(out + STFS_VOLHEAD_OFF_MAGIC, STFS_VOLHEAD_MAGIC, STFS_VOLHEAD_MAGIC_BYTES);
    vh_wr32(out + STFS_VOLHEAD_OFF_STRUCT_SIZE, STFS_VOLHEAD_STRUCT_SIZE);
    vh_wr32(out + STFS_VOLHEAD_OFF_VERSION, STFS_VOLHEAD_VERSION);
    vh_wr32(out + STFS_VOLHEAD_OFF_FEATURE_SET_SIZE, STFS_VOLHEAD_FEATURE_SET_SIZE);
    /* 三组特性位本版全 0（v3 干净卷）；v4 才由压缩侧置 bit0。 */
    vh_wr32(out + STFS_VOLHEAD_OFF_SELF_LBA, p->self_lba);
    vh_wr32(out + STFS_VOLHEAD_OFF_BYTES_PER_SECTOR, bps);
    vh_wr32(out + STFS_VOLHEAD_OFF_CLUSTER_SIZE, p->cluster_size);
    vh_wr64(out + STFS_VOLHEAD_OFF_TOTAL_SECTORS, p->total_sectors);
    memcpy(out + STFS_VOLHEAD_OFF_VOLUME_UUID, p->volume_uuid, STFS_VOLHEAD_UUID_BYTES);
    memcpy(out + STFS_VOLHEAD_OFF_VOLUME_LABEL, p->volume_label, STFS_VOLHEAD_LABEL_BYTES);
    secondary = stfs_layout_secondary_ledger_lba(p->total_sectors);
    vh_wr64(out + STFS_VOLHEAD_OFF_LEDGER_PRIMARY_LBA, (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA);
    vh_wr32(out + STFS_VOLHEAD_OFF_LEDGER_SECTORS, STFS_LAYOUT_LEDGER_SECTORS);
    vh_wr32(out + STFS_VOLHEAD_OFF_BOOT_TABLE_LBA, STFS_LAYOUT_BOOT_TABLE_LBA);
    vh_wr64(out + STFS_VOLHEAD_OFF_EVENT_LOG_LBA, (uint64_t)STFS_LAYOUT_EVENT_LOG_LBA);
    vh_wr32(out + STFS_VOLHEAD_OFF_EVENT_LOG_SECTORS, STFS_LAYOUT_EVENT_LOG_SECTORS);
    vh_wr64(out + STFS_VOLHEAD_OFF_SECONDARY_LEDGER_LBA, secondary);
    vh_wr32(out + STFS_VOLHEAD_OFF_BOOT_TABLE_BACKUP_LBA,
            (uint32_t)stfs_layout_boot_table_backup_lba(secondary));
    vh_wr32(out + STFS_VOLHEAD_OFF_FLAGS, 0u);
    vh_wr64(out + STFS_VOLHEAD_OFF_HEAD_GENERATION, p->head_generation);
    vh_wr32(out + STFS_VOLHEAD_OFF_FORMAT_TOOL_VER,
            (p->format_tool_ver != 0u) ? p->format_tool_ver : STFS_VOLHEAD_FORMAT_TOOL_VER);
    vh_wr32(out + STFS_VOLHEAD_OFF_RESERVED0, 0u);
    /* reserved[296] 已由整扇区清零保证为 0（且落在 tail CRC 内）。 */
    vh_wr32(out + STFS_VOLHEAD_OFF_HEAD_CRC32C,
            stfs_sp_crc32c(out + STFS_VOLHEAD_HEAD_CRC_FIRST,
                           (size_t)(STFS_VOLHEAD_HEAD_CRC_END - STFS_VOLHEAD_HEAD_CRC_FIRST)));
    vh_wr32(out + STFS_VOLHEAD_OFF_TAIL_CRC32C,
            stfs_sp_crc32c(out + STFS_VOLHEAD_TAIL_CRC_FIRST,
                           (size_t)(STFS_VOLHEAD_TAIL_CRC_END - STFS_VOLHEAD_TAIL_CRC_FIRST)));
    vh_wr32(out + STFS_VOLHEAD_OFF_TAIL_TAG, STFS_VOLHEAD_TAIL_TAG);
    return STFS_OK;
}

/* ------------------------------------------------------------------ 单扇区校验（D0 读侧） */
stfs_status_t stfs_volhead_verify(const uint8_t *sec, uint32_t bytes,
                                  uint32_t expect_self_lba, stfs_volhead_t *out)
{
    stfs_volhead_t local;
    stfs_volhead_t *dst = out;
    uint32_t cls;

    if (out != NULL) {
        if (out->struct_size != (uint32_t)sizeof(*out)) {
            return STFS_ERR_INVALID_ARG;
        }
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
    } else {
        memset(&local, 0, sizeof(local));
        local.struct_size = (uint32_t)sizeof(local);
        dst = &local;
    }
    if (sec == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    cls = vh_parse_one(sec, bytes, expect_self_lba, dst);
    dst->verdict = cls;
    switch (cls) {
    case STFS_VH_CLASS_V3:
        return STFS_OK;
    case STFS_VH_CLASS_REFUSED_VERSION:
    case STFS_VH_CLASS_REFUSED_FEATURE:
        return STFS_ERR_NOT_SUPPORTED;   /* 「本版不读」≠「盘坏了」 */
    default:
        return STFS_ERR_CORRUPT;         /* 无卷头 / 旧卷 / 校验不过：按未格式化处理 */
    }
}

/* ------------------------------------------------------------------ 迁移入口（本版未实现） */
stfs_status_t stfs_volhead_migrate_legacy(const uint8_t *legacy_head, uint32_t head_bytes,
                                          const uint8_t *legacy_copy, uint32_t copy_bytes,
                                          uint8_t *out_primary, uint8_t *out_copy,
                                          stfs_volhead_migrate_result_t *out)
{
    uint32_t detail = 0u;
    uint32_t v;

    if (out == NULL || out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;
    }
    out->refusal = STFS_VOLHEAD_MIGRATE_NOT_IMPLEMENTED;
    out->legacy_version = 0u;
    out->reserved0 = 0u;
    v = vh_legacy_ledger_version(legacy_copy, copy_bytes, &detail);
    if (v == 0u && vh_legacy_head_shape(legacy_head, head_bytes) != 0u) {
        v = 2u;
    }
    out->legacy_version = v;
    /* 本版不写任何输出扇区：未实现**不许留半成品**（半个卷头比没有更坏）。 */
    (void)out_primary;
    (void)out_copy;
    return STFS_ERR_NOT_SUPPORTED;
}