/*
 * d0_format_marker.c — 意图记录（marker）的构造/自校验 + 补全动作的输入检查与计算
 * ============================================================================
 * 见 `d0_format_marker.h` 的契约说明。本文件是**纯函数层**：
 *   无系统头（freestanding）、无 IO、无分配、无打印；CRC32C 只调包 20 的
 *   `stfs_sp_crc32c()`（唯一实现点，本包不另写多项式）。
 *
 * 读代码的顺序建议：扇区偏移表（§1 注释）→ build/parse → d0_resume_plan。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_format_marker.h"
#include "safepath.h"   /* stfs_sp_crc32c()：CRC32C 唯一实现点（包 20） */

/* ==========================================================================
 * 1. 盘上偏移（单一事实源；**不允许**在别处再抄一遍这些数字）
 * ==========================================================================
 * 小端，定长 256 B 头记录：
 *   [  0,  8) magic            "STFSFMR1"
 *   [  8, 12) struct_size      = 256
 *   [ 12, 16) version          = 1
 *   [ 16, 20) state            1 = BEGIN / 2 = CLEAR
 *   [ 20, 24) seq              > 0
 *   [ 24, 28) origin           1 = TOOL / 2 = API
 *   [ 28, 32) cluster_size     4096 / 16384 / 65536
 *   [ 32, 40) total_sectors
 *   [ 40, 48) vol_attrs
 *   [ 48, 56) journal_total_bytes
 *   [ 56, 64) root_log_cluster
 *   [ 64, 72) checkpoint_cluster
 *   [ 72, 80) crossfile_start_cluster
 *   [ 80, 84) crossfile_clusters
 *   [ 84, 88) label_len        <= 64
 *   [ 88, 92) format_flags     STFS_FORMAT_*（原样重放，不解释）
 *   [ 92, 96) reserved0        必须 0
 *   [ 96,112) uuid
 *   [112,128) fs_type_guid     显示序（与 d0_format_request_t 同口径）
 *   [128,192) label            64 B，label_len 之外全 0
 *   [192,252) reserved1        必须 0（在 CRC 覆盖内）
 *   [252,256) crc32c           覆盖 [0,252)
 *   [256,512) reserved_big     **不在 CRC 覆盖内** ⇒ 解析时显式禁零
 */
#define MK_OFF_MAGIC        0u
#define MK_OFF_STRUCT_SIZE  8u
#define MK_OFF_VERSION      12u
#define MK_OFF_STATE        16u
#define MK_OFF_SEQ          20u
#define MK_OFF_ORIGIN       24u
#define MK_OFF_CLUSTER      28u
#define MK_OFF_TOTAL        32u
#define MK_OFF_VOL_ATTRS    40u
#define MK_OFF_JOURNAL      48u
#define MK_OFF_ROOT_LOG     56u
#define MK_OFF_CHECKPOINT   64u
#define MK_OFF_CROSSFILE    72u
#define MK_OFF_XF_CLUSTERS  80u
#define MK_OFF_LABEL_LEN    84u
#define MK_OFF_FLAGS        88u
#define MK_OFF_RESERVED0    92u
#define MK_OFF_UUID         96u
#define MK_OFF_FS_GUID      112u
#define MK_OFF_LABEL        128u
#define MK_OFF_RESERVED1    192u

/* 偏移表本身就是契约：任何一行漂移都必须在编译期红（与 d0_selfdesc.c 同一纪律）。 */
STFS_STATIC_ASSERT(MK_OFF_TOTAL == 32u, "total_sectors 落位固定且 8 字节对齐");
STFS_STATIC_ASSERT(MK_OFF_UUID == 96u, "uuid 落位固定");
STFS_STATIC_ASSERT(MK_OFF_LABEL == 128u, "label 落位固定");
STFS_STATIC_ASSERT(D0_MARKER_CRC_OFFSET == 252u, "CRC 落在头记录最后 4 字节");
STFS_STATIC_ASSERT(D0_MARKER_RESERVED_BIG == D0_MARKER_STRUCT_SIZE,
                   "预埋区紧接头记录尾部（忽略它等于允许尾部被改）");

/* ==========================================================================
 * 2. 字节序小工具（freestanding：不引 <string.h>，与包内既有做法一致）
 * ========================================================================== */

static void mk_zero(uint8_t *p, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++) {
        p[i] = 0u;
    }
}

static void mk_put32(uint8_t *p, uint32_t v)
{
    uint32_t i;
    for (i = 0u; i < 4u; i++) {
        p[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
    }
}

static void mk_put64(uint8_t *p, uint64_t v)
{
    uint32_t i;
    for (i = 0u; i < 8u; i++) {
        p[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
    }
}

static uint32_t mk_get32(const uint8_t *p)
{
    uint32_t v = 0u;
    uint32_t i;
    for (i = 0u; i < 4u; i++) {
        v |= ((uint32_t)p[i]) << (8u * i);
    }
    return v;
}

static uint64_t mk_get64(const uint8_t *p)
{
    uint64_t v = 0u;
    uint32_t i;
    for (i = 0u; i < 8u; i++) {
        v |= ((uint64_t)p[i]) << (8u * i);
    }
    return v;
}

static uint32_t mk_cluster_ok(uint32_t c)
{
    return STFS_CLUSTER_SIZE_VALID(c) ? 1u : 0u;   /* 三档判据唯一源：契约（30 的别名） */
}

/* ==========================================================================
 * 3. 构造
 * ========================================================================== */

stfs_status_t d0_marker_build(uint8_t *sec, const d0_marker_t *m)
{
    uint32_t i;

    if (sec == NULL || m == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 字段域先判：写一个自己都读不回来的意图记录比不写更糟。 */
    if (m->struct_size != (uint32_t)sizeof(*m) ||
        (m->state != D0_MARKER_STATE_BEGIN && m->state != D0_MARKER_STATE_CLEAR) ||
        (m->origin != D0_MARKER_ORIGIN_TOOL && m->origin != D0_MARKER_ORIGIN_API) ||
        m->seq == 0u || mk_cluster_ok(m->cluster_size) == 0u ||
        m->label_len > (uint32_t)STFS_META_LABEL_BYTES || m->total_sectors == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    mk_zero(sec, (uint32_t)STFS_ST_SECTOR_BYTES);
    mk_put64(sec + MK_OFF_MAGIC, D0_MARKER_MAGIC);
    mk_put32(sec + MK_OFF_STRUCT_SIZE, D0_MARKER_STRUCT_SIZE);
    mk_put32(sec + MK_OFF_VERSION, D0_MARKER_VERSION);
    mk_put32(sec + MK_OFF_STATE, m->state);
    mk_put32(sec + MK_OFF_SEQ, m->seq);
    mk_put32(sec + MK_OFF_ORIGIN, m->origin);
    mk_put32(sec + MK_OFF_CLUSTER, m->cluster_size);
    mk_put64(sec + MK_OFF_TOTAL, m->total_sectors);
    mk_put64(sec + MK_OFF_VOL_ATTRS, m->vol_attrs);
    mk_put64(sec + MK_OFF_JOURNAL, m->journal_total_bytes);
    mk_put64(sec + MK_OFF_ROOT_LOG, m->root_log_cluster);
    mk_put64(sec + MK_OFF_CHECKPOINT, m->checkpoint_cluster);
    mk_put64(sec + MK_OFF_CROSSFILE, m->crossfile_start_cluster);
    mk_put32(sec + MK_OFF_XF_CLUSTERS, m->crossfile_clusters);
    mk_put32(sec + MK_OFF_LABEL_LEN, m->label_len);
    mk_put32(sec + MK_OFF_FLAGS, m->format_flags);
    for (i = 0u; i < 16u; i++) {
        sec[MK_OFF_UUID + i] = m->uuid[i];
        sec[MK_OFF_FS_GUID + i] = m->fs_type_guid[i];
    }
    for (i = 0u; i < m->label_len; i++) {
        sec[MK_OFF_LABEL + i] = (uint8_t)m->label[i];
    }
    /* CRC 覆盖 [0,252)；reserved1 已由整扇区清零保证为 0 且被 CRC 覆盖。 */
    mk_put32(sec + D0_MARKER_CRC_OFFSET,
             stfs_sp_crc32c(sec, (size_t)D0_MARKER_CRC_OFFSET));
    return STFS_OK;
}

stfs_status_t d0_marker_build_clear(uint8_t *sec, const d0_marker_t *begin)
{
    d0_marker_t c;

    if (sec == NULL || begin == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    c = *begin;
    c.state = D0_MARKER_STATE_CLEAR;
    return d0_marker_build(sec, &c);
}

/* ==========================================================================
 * 4. 自校验（动作的输入检查）
 * ========================================================================== */

uint32_t d0_marker_sector_blank(const uint8_t *sec)
{
    uint32_t i;

    if (sec == NULL) {
        return 0u;
    }
    for (i = 0u; i < (uint32_t)STFS_ST_SECTOR_BYTES; i++) {
        if (sec[i] != 0u) {
            return 0u;
        }
    }
    return 1u;
}

stfs_status_t d0_marker_parse(const uint8_t *sec, d0_marker_t *out)
{
    d0_marker_t m;
    uint32_t i;

    if (sec == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (mk_get64(sec + MK_OFF_MAGIC) != D0_MARKER_MAGIC) {
        /* **这里没有我们的记录**（老卷/外来内容/空槽）⇒ 与「有残骸」必须分开报。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (mk_get32(sec + MK_OFF_STRUCT_SIZE) != D0_MARKER_STRUCT_SIZE ||
        mk_get32(sec + MK_OFF_VERSION) != D0_MARKER_VERSION) {
        return STFS_ERR_CORRUPT;
    }
    mk_zero((uint8_t *)&m, (uint32_t)sizeof(m));
    m.struct_size = (uint32_t)sizeof(m);
    m.state = mk_get32(sec + MK_OFF_STATE);
    m.seq = mk_get32(sec + MK_OFF_SEQ);
    m.origin = mk_get32(sec + MK_OFF_ORIGIN);
    m.cluster_size = mk_get32(sec + MK_OFF_CLUSTER);
    m.total_sectors = mk_get64(sec + MK_OFF_TOTAL);
    m.vol_attrs = mk_get64(sec + MK_OFF_VOL_ATTRS);
    m.journal_total_bytes = mk_get64(sec + MK_OFF_JOURNAL);
    m.root_log_cluster = mk_get64(sec + MK_OFF_ROOT_LOG);
    m.checkpoint_cluster = mk_get64(sec + MK_OFF_CHECKPOINT);
    m.crossfile_start_cluster = mk_get64(sec + MK_OFF_CROSSFILE);
    m.crossfile_clusters = mk_get32(sec + MK_OFF_XF_CLUSTERS);
    m.label_len = mk_get32(sec + MK_OFF_LABEL_LEN);
    m.format_flags = mk_get32(sec + MK_OFF_FLAGS);
    for (i = 0u; i < 16u; i++) {
        m.uuid[i] = sec[MK_OFF_UUID + i];
        m.fs_type_guid[i] = sec[MK_OFF_FS_GUID + i];
    }
    for (i = 0u; i < (uint32_t)STFS_META_LABEL_BYTES; i++) {
        m.label[i] = (char)sec[MK_OFF_LABEL + i];
    }
    /* 字段域自洽（形状不对 ⇒ 算不出来，不猜）。 */
    if ((m.state != D0_MARKER_STATE_BEGIN && m.state != D0_MARKER_STATE_CLEAR) ||
        (m.origin != D0_MARKER_ORIGIN_TOOL && m.origin != D0_MARKER_ORIGIN_API) ||
        m.seq == 0u || mk_cluster_ok(m.cluster_size) == 0u ||
        m.label_len > (uint32_t)STFS_META_LABEL_BYTES || m.total_sectors == 0u) {
        return STFS_ERR_CORRUPT;
    }
    /* label 的 label_len 之外必须全 0（CRC 已覆盖，但这让「同内容不同填充」不可表达）。 */
    for (i = m.label_len; i < (uint32_t)STFS_META_LABEL_BYTES; i++) {
        if (sec[MK_OFF_LABEL + i] != 0u) {
            return STFS_ERR_CORRUPT;
        }
    }
    /* reserved0 / reserved1 必须 0（在 CRC 覆盖内，仍显式判：它们是「将来可用」的声明）。 */
    if (mk_get32(sec + MK_OFF_RESERVED0) != 0u) {
        return STFS_ERR_CORRUPT;
    }
    for (i = MK_OFF_RESERVED1; i < D0_MARKER_CRC_OFFSET; i++) {
        if (sec[i] != 0u) {
            return STFS_ERR_CORRUPT;
        }
    }
    if (stfs_sp_crc32c(sec, (size_t)D0_MARKER_CRC_OFFSET) !=
        mk_get32(sec + D0_MARKER_CRC_OFFSET)) {
        return STFS_ERR_CORRUPT;
    }
    /* [256,512)：**不在 CRC 覆盖内** ⇒ 只能靠这条显式禁零抓（同 d0_selfdesc 的规则⑤）。 */
    for (i = D0_MARKER_RESERVED_BIG; i < (uint32_t)STFS_ST_SECTOR_BYTES; i++) {
        if (sec[i] != 0u) {
            return STFS_ERR_CORRUPT;
        }
    }
    *out = m;
    return STFS_OK;
}

stfs_status_t d0_marker_to_meta_request(const d0_marker_t *m,
                                        stfs_meta_format_request_t *out)
{
    uint32_t i;

    if (m == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    mk_zero((uint8_t *)out, (uint32_t)sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->cluster_size = m->cluster_size;
    /* 半格式化期间不可能登记引导条目（条目只能由挂载后的写产生）⇒ 目标态恒空表。 */
    out->boot_entry_count = 0u;
    out->root_log_cluster = m->root_log_cluster;
    out->checkpoint_cluster = m->checkpoint_cluster;
    out->crossfile_start_cluster = m->crossfile_start_cluster;
    out->crossfile_clusters = m->crossfile_clusters;
    out->journal_total_bytes = m->journal_total_bytes;
    out->vol_attrs = m->vol_attrs;
    for (i = 0u; i < 16u; i++) {
        out->uuid[i] = m->uuid[i];
        out->fs_type_guid[i] = m->fs_type_guid[i];
    }
    for (i = 0u; i < m->label_len; i++) {
        out->label[i] = m->label[i];
    }
    return STFS_OK;
}

/* ==========================================================================
 * 5. 「把这次格式化做完」这个动作：输入检查 + 计划
 * ========================================================================== */

/* 选中两份 marker 里的一份：都有效时取 seq 较大者；同 seq 不同内容 ⇒ 矛盾。 */
stfs_status_t d0_marker_select(const uint8_t *pa, const uint8_t *pb,
                               d0_marker_t *out, uint32_t *out_why)
{
    d0_marker_t a;
    d0_marker_t b;
    stfs_status_t ra;
    stfs_status_t rb;

    *out_why = D0_ACT_WHY_NONE;
    ra = d0_marker_parse(pa, &a);
    rb = d0_marker_parse(pb, &b);
    if (ra == STFS_OK && rb == STFS_OK) {
        if (a.seq == b.seq) {
            /* 同序号 ⇒ 必须是同一份内容（同一写点写出的两份）。不同 ⇒ 输入自相矛盾。 */
            if (a.state != b.state || a.origin != b.origin ||
                a.cluster_size != b.cluster_size ||
                a.total_sectors != b.total_sectors ||
                a.root_log_cluster != b.root_log_cluster ||
                a.label_len != b.label_len) {
                *out_why = D0_ACT_WHY_MARKER_AMBIGUOUS;
                return STFS_ERR_CORRUPT;
            }
        }
        *out = (a.seq >= b.seq) ? a : b;
        return STFS_OK;
    }
    if (ra == STFS_OK) {
        *out = a;              /* 主有效、备空/坏 ⇒ 按主处理（备只是冗余）。 */
        return STFS_OK;
    }
    if (rb == STFS_OK) {
        *out = b;
        return STFS_OK;
    }
    if (ra == STFS_ERR_INVALID_ARG || rb == STFS_ERR_INVALID_ARG) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 两份都不是「空」⇒ 有我们的魔数但读不回来 = k=0′ 残骸。 */
    if (ra == STFS_ERR_CORRUPT || rb == STFS_ERR_CORRUPT) {
        *out_why = D0_ACT_WHY_MARKER_RESIDUE;
    } else {
        *out_why = D0_ACT_WHY_NO_MARKER;
    }
    return STFS_ERR_CORRUPT;
}

/* 字段级互证：主总账（S3 的产物）与 marker（S0 的意图）必须陈述同一件事。 */
static uint32_t mk_crosscheck(const d0_marker_t *m, const stfs_meta_ledger_view_t *v,
                              d0_resume_plan_t *plan)
{
    uint32_t i;

    if (v->format_minor < (uint32_t)STFS_DISK_FORMAT_MINOR_REVERSE_PTR) {
        /* 🟥 旧档：**选择**不顺手升级（见头文件 why 注释）。 */
        plan->action = D0_ACT_NOT_SUPPORTED;
        plan->why = D0_ACT_WHY_OLD_FORMAT_MINOR;
        plan->why_field = D0_ACT_FIELD_FORMAT_MINOR;
        plan->expect_value = (uint64_t)STFS_DISK_FORMAT_MINOR_REVERSE_PTR;
        plan->got_value = (uint64_t)v->format_minor;
        return 0u;
    }
    if (v->cluster_size != m->cluster_size) {
        plan->why_field = D0_ACT_FIELD_CLUSTER_SIZE;
        plan->expect_value = (uint64_t)m->cluster_size;
        plan->got_value = (uint64_t)v->cluster_size;
        return 1u;
    }
    if (v->root_log_cluster != m->root_log_cluster) {
        plan->why_field = D0_ACT_FIELD_ROOT_LOG;
        plan->expect_value = m->root_log_cluster;
        plan->got_value = v->root_log_cluster;
        return 1u;
    }
    if (v->checkpoint_cluster != m->checkpoint_cluster) {
        plan->why_field = D0_ACT_FIELD_CHECKPOINT;
        plan->expect_value = m->checkpoint_cluster;
        plan->got_value = v->checkpoint_cluster;
        return 1u;
    }
    if (v->crossfile_start_cluster != m->crossfile_start_cluster ||
        v->crossfile_clusters != m->crossfile_clusters) {
        plan->why_field = D0_ACT_FIELD_CROSSFILE;
        plan->expect_value = m->crossfile_start_cluster;
        plan->got_value = v->crossfile_start_cluster;
        return 1u;
    }
    if (v->journal_total_bytes != m->journal_total_bytes) {
        plan->why_field = D0_ACT_FIELD_JOURNAL_BYTES;
        plan->expect_value = m->journal_total_bytes;
        plan->got_value = v->journal_total_bytes;
        return 1u;
    }
    if (v->vol_attrs != m->vol_attrs) {
        plan->why_field = D0_ACT_FIELD_VOL_ATTRS;
        plan->expect_value = m->vol_attrs;
        plan->got_value = v->vol_attrs;
        return 1u;
    }
    for (i = 0u; i < 16u; i++) {
        if (v->uuid[i] != m->uuid[i]) {
            plan->why_field = D0_ACT_FIELD_UUID;
            return 1u;
        }
        if ((uint8_t)v->fs_type_guid[i] != m->fs_type_guid[i]) {
            plan->why_field = D0_ACT_FIELD_FS_TYPE_GUID;
            return 1u;
        }
    }
    for (i = 0u; i < (uint32_t)STFS_META_LABEL_BYTES; i++) {
        uint8_t want = (i < m->label_len) ? (uint8_t)m->label[i] : 0u;
        if ((uint8_t)v->label[i] != want) {
            plan->why_field = D0_ACT_FIELD_LABEL;
            return 1u;
        }
    }
    return 0u;
}

/* 观测必须是某个 k 的**前缀**：掉电只会留下「前 k 步已写、后面全没」。
 *
 * ★task-212（2026-12-16，顺序对齐）：步序 = **真实落盘顺序**。
 *   task-200 起 40 的 stfs_meta_ledger_format() 最先写卷头（LBA0 主 / LBA2 副），
 *   再写引导表（主/副）、总账（主/副）；工具路径之后才是根日志区头（S5）。
 *   旧模型把卷头排在最后（那是 v2 自述时代），于是「卷头已写、引导表未写」这种
 *   **真实**掉电形态被判 NOT_A_PREFIX ⇒ CANNOT（零写安全，但少补）。
 *   观测粒度：卷头两份由 `selfdesc` 一个字段代表（两份都校验通过=VALID；只写了主份或
 *   被撕裂=BROKEN，仍算「已开始写这一项」——重写由 need_selfdesc/need_ledger 幂等覆盖；
 *   两份都没写过才是 ABSENT）。vbr_present（仅魔数在不在）只用于汇报，不再参与前缀模型。 */
static uint32_t mk_prefix_ok(const d0_resume_obs_t *o, uint32_t origin,
                             uint32_t *out_k)
{
    uint32_t steps[8];
    uint32_t idx = 0u;
    uint32_t k = 0u;
    uint32_t i;
    uint32_t seen_missing = 0u;

    steps[idx++] = o->selfdesc;        /* 卷头（主+副）：task-200 起最先写 */
    steps[idx++] = o->boot_primary;
    steps[idx++] = o->boot_secondary;
    steps[idx++] = o->ledger_primary;
    steps[idx++] = o->ledger_secondary;
    if (origin == D0_MARKER_ORIGIN_TOOL) {
        steps[idx++] = o->journal_head;
    }
    for (i = 0u; i < idx; i++) {
        if (steps[i] == D0_OBS_ABSENT) {
            seen_missing = 1u;
        } else if (seen_missing != 0u) {
            return 0u;   /* 后面的步骤在、前面的不在 ⇒ 不是掉电形态。 */
        } else {
            k = i + 1u;
        }
    }
    *out_k = k;
    return 1u;
}

stfs_status_t d0_resume_plan(const uint8_t *sec_primary, const uint8_t *sec_backup,
                             const d0_resume_obs_t *obs, d0_resume_plan_t *plan)
{
    d0_marker_t m;
    stfs_status_t rc;
    uint32_t why = D0_ACT_WHY_NONE;
    uint32_t k = 0u;

    if (sec_primary == NULL || sec_backup == NULL || obs == NULL || plan == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (obs->struct_size != 0u && obs->struct_size < (uint32_t)sizeof(*obs)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    mk_zero((uint8_t *)plan, (uint32_t)sizeof(*plan));
    plan->struct_size = (uint32_t)sizeof(*plan);
    plan->action = D0_ACT_CANNOT;
    plan->why = D0_ACT_WHY_NONE;
    plan->why_field = D0_ACT_FIELD_NONE;

    rc = d0_marker_select(sec_primary, sec_backup, &m, &why);
    if (rc != STFS_OK) {
        plan->why = why;
        /* 没有 marker 时：自述完整 ⇒ 已是正常卷（零写），否则没有可算的东西。 */
        if (why == D0_ACT_WHY_NO_MARKER && obs->selfdesc == D0_OBS_VALID) {
            plan->action = D0_ACT_NOOP;
            plan->why = D0_ACT_WHY_ALREADY_COMPLETE;
            plan->observed_k = 8u;
        }
        return STFS_OK;   /* 判定完成（结论在 plan 里）；参数/形状错误才返回负值。 */
    }
    plan->marker = m;
    plan->origin = m.origin;
    plan->total_sectors = m.total_sectors;

    /* ② 容量互证（marker 记的卷容量必须就是这块介质的容量）。 */
    if (obs->capacity_sectors == 0u || obs->capacity_sectors != m.total_sectors) {
        plan->why = D0_ACT_WHY_GEOMETRY;
        plan->why_field = D0_ACT_FIELD_TOTAL_SECTORS;
        plan->expect_value = m.total_sectors;
        plan->got_value = obs->capacity_sectors;
        return STFS_OK;
    }

    /* marker 状态：CLEAR = 格式化已记账完成。 */
    if (m.state == D0_MARKER_STATE_CLEAR) {
        if (obs->selfdesc == D0_OBS_VALID) {
            plan->action = D0_ACT_NOOP;
            plan->why = D0_ACT_WHY_ALREADY_COMPLETE;
            plan->observed_k = 8u;
            plan->clear_marker = 0u;
            return STFS_OK;
        }
        /* marker 说完成、完成证明却不在：输入自相矛盾 ⇒ 不写。 */
        plan->why = D0_ACT_WHY_PROOF_MISSING;
        return STFS_OK;
    }

    /* ③ 主总账可信时：与 marker 逐字段互证（k=3 起的「两份独立陈述」）。 */
    if (obs->ledger_primary == D0_OBS_VALID) {
        if (obs->primary_view.valid == 0u) {
            plan->why = D0_ACT_WHY_LEDGER_CONTRADICT;
            plan->why_field = D0_ACT_FIELD_NONE;
            return STFS_OK;
        }
        if (mk_crosscheck(&m, &obs->primary_view, plan) != 0u) {
            plan->action = D0_ACT_CANNOT;
            plan->why = D0_ACT_WHY_LEDGER_CONTRADICT;
            return STFS_OK;
        }
        if (plan->action == D0_ACT_NOT_SUPPORTED) {
            return STFS_OK;   /* 旧 minor：🟥 不升级，零写。 */
        }
    }

    /*
     * ④ 根日志区有内容但认不出 ⇒ 无法证明「未初始化」⇒ 不覆盖（仅 TOOL 路径涉及 S5）。
     *
     * **顺序在「前缀」之前**：这一条的结论更具体、也更安全（"这块区域不是空的，我不能
     * 证明它是我写的"比"形状不像掉电前缀"更直接说明为什么不能动它）；若反过来，
     * 「日志区有内容 + 前几步缺」会被报成笼统的非前缀，读的人不知道是**哪块区域**不让写。
     */
    if (m.origin == D0_MARKER_ORIGIN_TOOL && obs->journal_head == D0_OBS_BROKEN) {
        plan->why = D0_ACT_WHY_JOURNAL_UNKNOWN;
        return STFS_OK;
    }

    /* ⑤ 观测必须是某个 k 的前缀（掉电只会留下「前 k 步已写、后面全没」）。 */
    if (mk_prefix_ok(obs, m.origin, &k) == 0u) {
        plan->why = D0_ACT_WHY_NOT_A_PREFIX;
        plan->got_value = (uint64_t)k;
        return STFS_OK;
    }
    plan->observed_k = k;

    /* ⑥ 目标态：按「还缺哪几步」决定；全部就绪 ⇒ 只剩清 marker（CLEAR_ONLY）。
     *   ★task-212：task-200 后卷头**最先写**，「selfdesc 有效」不再等于完成证明
     *   （只写了卷头就掉电时，旧判据会把它当完成 ⇒ 只清 marker —— 现在改成按观测缺口判）。 */
    plan->action = D0_ACT_DONE;
    plan->why = D0_ACT_WHY_NONE;
    /* 引导表主/副 + 总账主/副任一不 VALID ⇒ 重跑 40 的格式化入口（它同时写卷头 + 引导表 + 总账；
     * 每一步都是 marker 的纯函数 ⇒ 幂等）。 */
    plan->need_ledger = ((obs->boot_primary == D0_OBS_VALID &&
                          obs->boot_secondary == D0_OBS_VALID &&
                          obs->ledger_primary == D0_OBS_VALID &&
                          obs->ledger_secondary == D0_OBS_VALID) ? 0u : 1u);
    /* S5：**只有工具路径的目标态含它**（API 路径从不初始化根日志区；BROKEN 已在 ④ 拒）。 */
    plan->need_journal = (m.origin == D0_MARKER_ORIGIN_TOOL &&
                          obs->journal_head != D0_OBS_VALID) ? 1u : 0u;
    /* 卷头两份（纯函数构造）；selfdesc VALID ⇒ 不必重写。 */
    plan->need_selfdesc = (obs->selfdesc == D0_OBS_VALID) ? 0u : 1u;
    plan->clear_marker = 1u;    /* S8 */
    if (plan->need_ledger == 0u && plan->need_journal == 0u && plan->need_selfdesc == 0u) {
        plan->why = D0_ACT_WHY_CLEAR_ONLY;
        return STFS_OK;
    }
    rc = d0_marker_to_meta_request(&m, &plan->meta_req);
    return rc;
}
