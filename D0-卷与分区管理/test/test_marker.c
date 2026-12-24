/*
 * test/test_marker.c — 半格式化**意图记录**与补全**动作**的纯逻辑用例（1a）
 * ============================================================================
 * 证据：`AC-D0.36`（本文件）。设计依据：`docs/SELFHEAL-DESIGN-2026-12-14.md`；
 *        本阶段验收：`docs/SELFHEAL-1A-2026-12-14.md`。
 *
 * 这里只测**纯函数**（marker 构造/自校验、`d0_resume_plan` 的输入检查与计划）：
 *   · 落盘/回读/五步读数在 `tools/test_selfheal_1a.py`（真镜像、按 LBA 精确造损坏）；
 *   · 本文件不碰设备、不做 IO（与包内其他用例同一纪律）。
 *
 * 覆盖（每条都带**能红**的负对照，见 `[D0-AC-D0.36-NEG]`）：
 *   ① build→parse 逐字段回转；空槽判定；
 *   ② 篡改：魔数 / 载荷位 / 预埋区 / label 填充 —— 四类都必须被**对应判据**抓到
 *      （魔数不符 ⇒ NOT_SUPPORTED「没有我们的记录」；其余 ⇒ CORRUPT「有残骸」）；
 *   ③ 计划：无 marker+完成证明=正常；残骸=拒；k=1/k=3/k=7 的 need_*；
 *      marker 与主总账矛盾=拒（k=3 互证）；旧 minor=NOT_SUPPORTED；非前缀=拒；
 *      几何不符=拒；API 路径**不要求** S5。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_format_marker.h"
#include "safepath.h"

#include <stdio.h>

static int mk_fail;
static int mk_checks;

static void mk_expect(int cond, const char *what)
{
    mk_checks++;
    if (cond == 0) {
        mk_fail++;
        printf("  [FAIL] %s\n", what);
    }
}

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

static void mk_fix_crc(uint8_t *sec)
{
    mk_put32(sec + D0_MARKER_CRC_OFFSET,
             stfs_sp_crc32c(sec, (size_t)D0_MARKER_CRC_OFFSET));
}

static void mk_fill(d0_marker_t *m)
{
    uint32_t i;

    mk_zero((uint8_t *)m, (uint32_t)sizeof(*m));
    m->struct_size = (uint32_t)sizeof(*m);
    m->state = D0_MARKER_STATE_BEGIN;
    m->seq = 1u;
    m->origin = D0_MARKER_ORIGIN_TOOL;
    m->cluster_size = 4096u;
    m->total_sectors = 262144u;
    m->vol_attrs = STFS_VOLATTR_HAS_SECONDARY_LEDGER;
    m->journal_total_bytes = 65536u;
    m->root_log_cluster = 2u;
    m->checkpoint_cluster = 1u;
    m->crossfile_start_cluster = 4u;
    m->crossfile_clusters = 8u;
    m->format_flags = 0u;
    for (i = 0u; i < 16u; i++) {
        m->uuid[i] = (uint8_t)(0x10u + i);
        m->fs_type_guid[i] = (uint8_t)(0x30u + i);
    }
    m->label[0] = (char)0x53;
    m->label[1] = (char)0x74;
    m->label[2] = (char)0x46;
    m->label[3] = (char)0x53;
    m->label_len = 4u;
}

/* 主总账视图：与 marker 完全一致（k=3 互证的「好评本」）。 */
static void mk_view(d0_marker_t *m, stfs_meta_ledger_view_t *v)
{
    uint32_t i;

    mk_zero((uint8_t *)v, (uint32_t)sizeof(*v));
    v->struct_size = (uint32_t)sizeof(*v);
    v->valid = 1u;
    v->ext_valid = 1u;
    v->format_minor = STFS_DISK_FORMAT_MINOR_REVERSE_PTR;
    v->version = STFS_DISK_FORMAT_VERSION;
    v->cluster_size = m->cluster_size;
    v->boot_entry_count = 0u;
    v->txn_id = 1u;
    v->checkpoint_cluster = (stfs_cluster_t)m->checkpoint_cluster;
    v->root_log_cluster = (stfs_cluster_t)m->root_log_cluster;
    v->crossfile_start_cluster = (stfs_cluster_t)m->crossfile_start_cluster;
    v->crossfile_clusters = m->crossfile_clusters;
    v->journal_total_bytes = m->journal_total_bytes;
    v->vol_attrs = m->vol_attrs;
    v->boot_table_lba = (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA;
    for (i = 0u; i < 16u; i++) {
        v->uuid[i] = m->uuid[i];
        v->fs_type_guid[i] = m->fs_type_guid[i];
    }
    for (i = 0u; i < (uint32_t)STFS_META_LABEL_BYTES; i++) {
        v->label[i] = (i < m->label_len) ? m->label[i] : (char)0;
    }
}

static void mk_obs_base(const d0_marker_t *m, d0_resume_obs_t *o)
{
    mk_zero((uint8_t *)o, (uint32_t)sizeof(*o));
    o->struct_size = (uint32_t)sizeof(*o);
    o->capacity_sectors = m->total_sectors;
}

static void mk_case_roundtrip(void)
{
    d0_marker_t m;
    d0_marker_t back;
    uint8_t sec[(uint32_t)STFS_ST_SECTOR_BYTES];
    uint32_t i;
    int same = 1;

    mk_fill(&m);
    mk_expect(d0_marker_build(sec, &m) == STFS_OK, "合法 marker 必须构造成功");
    mk_expect(d0_marker_sector_blank(sec) == 0u, "写出的扇区不得被判为「空」");
    for (i = D0_MARKER_RESERVED_BIG; i < (uint32_t)STFS_ST_SECTOR_BYTES; i++) {
        if (sec[i] != 0u) {
            same = 0;
        }
    }
    mk_expect(same == 1, "预埋区 [256,512) 必须全 0（尾部落位）");
    mk_expect(d0_marker_parse(sec, &back) == STFS_OK, "自己写的 marker 必须能读回");
    same = 1;
    for (i = 0u; i < (uint32_t)sizeof(m); i++) {
        if (((uint8_t *)&m)[i] != ((uint8_t *)&back)[i]) {
            same = 0;
        }
    }
    mk_expect(same == 1, "build→parse 必须逐字段回转一致");
    mk_expect(d0_marker_build_clear(sec, &m) == STFS_OK, "CLEAR 记录必须构造成功");
    mk_expect(d0_marker_parse(sec, &back) == STFS_OK &&
                  back.state == D0_MARKER_STATE_CLEAR &&
                  back.total_sectors == m.total_sectors,
              "CLEAR 记录只换 state、其余字段保留");
}

static void mk_case_tamper(void)
{
    d0_marker_t m;
    d0_marker_t back;
    uint8_t sec[(uint32_t)STFS_ST_SECTOR_BYTES];
    uint32_t caught = 0u;
    int control_ok;

    mk_fill(&m);
    mk_expect(d0_marker_build(sec, &m) == STFS_OK, "篡改用例前置：构造成功");
    control_ok = (d0_marker_parse(sec, &back) == STFS_OK) ? 1 : 0;

    /* ① 魔数不符 ⇒ NOT_SUPPORTED（「这里没有我们的记录」，不是残骸）。 */
    sec[0] ^= 0xFFu;
    if (d0_marker_parse(sec, &back) == STFS_ERR_NOT_SUPPORTED) {
        caught++;
    }
    sec[0] ^= 0xFFu;

    /* ② 载荷改一位（不重算 CRC）⇒ CORRUPT。 */
    sec[16] ^= 0x01u;
    if (d0_marker_parse(sec, &back) == STFS_ERR_CORRUPT) {
        caught++;
    }
    sec[16] ^= 0x01u;

    /* ③ 预埋区改一位（**不在 CRC 覆盖内**）⇒ 只能由显式禁零抓到。 */
    sec[400] = 0x5Au;
    if (d0_marker_parse(sec, &back) == STFS_ERR_CORRUPT) {
        caught++;
    }
    sec[400] = 0u;

    /* ④ label 的 label_len 之外非 0（**重算 CRC** ⇒ 只有填充判据能抓到）。 */
    sec[128u + 10u] = 0x41u;
    mk_fix_crc(sec);
    if (d0_marker_parse(sec, &back) == STFS_ERR_CORRUPT) {
        caught++;
    }
    sec[128u + 10u] = 0u;
    mk_fix_crc(sec);

    mk_expect(d0_marker_parse(sec, &back) == STFS_OK, "复原后必须重新合规（否则上面四条不是「抓到」而是恒红）");
    printf("[D0-AC-D0.36-NEG] %s （修好后绿 / 四类篡改各自被对应判据抓到：control=%d caught=%u）\n",
           (control_ok != 0 && caught == 4u) ? "PASS" : "FAIL", control_ok, (unsigned)caught);
}

static void mk_case_plan(void)
{
    d0_marker_t m;
    uint8_t pa[(uint32_t)STFS_ST_SECTOR_BYTES];
    uint8_t pb[(uint32_t)STFS_ST_SECTOR_BYTES];
    d0_resume_obs_t o;
    d0_resume_plan_t p;
    stfs_meta_ledger_view_t v;

    mk_fill(&m);

    /* —— ① 无 marker + 完成证明在 ⇒ 正常卷，零写。 —— */
    mk_zero(pa, (uint32_t)STFS_ST_SECTOR_BYTES);
    mk_zero(pb, (uint32_t)STFS_ST_SECTOR_BYTES);
    mk_obs_base(&m, &o);
    o.selfdesc = D0_OBS_VALID;
    o.capacity_sectors = 0u;   /* 正常卷的判定不看 capacity（没有 marker 就没有几何可比） */
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_NOOP && p.why == D0_ACT_WHY_ALREADY_COMPLETE,
              "无 marker + 自述完整 ⇒ NOOP（正常卷，不写任何字节）");

    /* —— ② 无 marker + 无完成证明 ⇒ 没有可算的东西（不是我方 / 新盘）。 —— */
    o.selfdesc = D0_OBS_ABSENT;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_CANNOT && p.why == D0_ACT_WHY_NO_MARKER,
              "无 marker + 无自述 ⇒ CANNOT(no_marker)（不许猜着补）");

    /* —— ③ k=0′：有我们的魔数但 CRC 不过 ⇒ 意图不可读。 —— */
    mk_expect(d0_marker_build(pa, &m) == STFS_OK, "前置：主份构造成功");
    mk_zero(pb, (uint32_t)STFS_ST_SECTOR_BYTES);
    pa[20] ^= 0x02u;
    o.selfdesc = D0_OBS_ABSENT;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_CANNOT && p.why == D0_ACT_WHY_MARKER_RESIDUE,
              "k=0′：CRC 不过 ⇒ CANNOT(marker_residue)（禁止猜意图）");
    pa[20] ^= 0x02u;

    /* —— ④ 容量不符 ⇒ 算不出与介质相符的摆位。 —— */
    mk_obs_base(&m, &o);
    o.capacity_sectors = m.total_sectors + 8u;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_CANNOT && p.why == D0_ACT_WHY_GEOMETRY &&
                  p.why_field == D0_ACT_FIELD_TOTAL_SECTORS &&
                  p.expect_value == m.total_sectors && p.got_value == o.capacity_sectors,
              "capacity ≠ marker.total_sectors ⇒ CANNOT(geometry) 并指明是哪两个数");

    /* —— ⑤ k=1（TOOL）：marker + 卷头（task-200 顺序：卷头最先写）⇒ 补其余 + 清 marker。
     *   ★task-212：这是「真实掉电在卷头已写、引导表未写」的形态；旧模型（卷头排最后）
     *   会把它判成 NOT_A_PREFIX ⇒ CANNOT（少补）。 —— */
    mk_obs_base(&m, &o);
    o.selfdesc = D0_OBS_VALID;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_DONE && p.observed_k == 1u &&
                  p.need_ledger == 1u && p.need_journal == 1u &&
                  p.need_selfdesc == 0u && p.clear_marker == 1u,
              "k=1(TOOL)：卷头已写、后面全缺 ⇒ DONE，补引导表/总账/日志头 + 清 marker，observed_k=1");
    /* 反向：引导表在而卷头不在 ⇒ 不是新顺序的掉电形态 ⇒ 仍 CANNOT(NOT_A_PREFIX)。 */
    mk_obs_base(&m, &o);
    o.boot_primary = D0_OBS_VALID;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_CANNOT && p.why == D0_ACT_WHY_NOT_A_PREFIX,
              "引导表在、卷头不在 ⇒ CANNOT(not_a_prefix)（新顺序的负对照）");
    /* 卷头只写了一份（selfdesc=BROKEN）也算「已开始写卷头」⇒ 前缀成立，need_selfdesc=1 重写两份。 */
    mk_obs_base(&m, &o);
    o.selfdesc = D0_OBS_BROKEN;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_DONE && p.observed_k == 1u &&
                  p.need_selfdesc == 1u && p.need_ledger == 1u,
              "卷头半写（selfdesc=BROKEN）⇒ 仍当前缀 k=1，need_selfdesc=1 重写两份");
    mk_expect(p.meta_req.cluster_size == m.cluster_size &&
                  p.meta_req.root_log_cluster == (stfs_cluster_t)m.root_log_cluster &&
                  p.meta_req.boot_entry_count == 0u,
              "计划里的包 40 请求必须由 marker 逐字段重放（空引导表）");

    /* —— ⑥ API 路径：目标态**没有** S5 ⇒ 即使日志区空也不要求写。 —— */
    m.origin = D0_MARKER_ORIGIN_API;
    mk_expect(d0_marker_build(pa, &m) == STFS_OK, "前置：API marker 构造成功");
    mk_obs_base(&m, &o);
    o.selfdesc = D0_OBS_VALID;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_DONE && p.need_journal == 0u && p.need_ledger == 1u &&
                  p.observed_k == 1u && p.need_selfdesc == 0u,
              "API 路径：卷头已写 ⇒ need_journal == 0（两条格式化路径目标态不同）");
    m.origin = D0_MARKER_ORIGIN_TOOL;
    mk_expect(d0_marker_build(pa, &m) == STFS_OK, "前置：恢复 TOOL marker");

    /* —— ⑦ 卷头+引导表主副+主总账在位（前缀 4 步）：marker 与主总账逐字段互证；矛盾 ⇒ 拒。 —— */
    mk_view(&m, &v);
    mk_obs_base(&m, &o);
    o.selfdesc = D0_OBS_VALID;
    o.boot_primary = D0_OBS_VALID;
    o.boot_secondary = D0_OBS_VALID;
    o.ledger_primary = D0_OBS_VALID;
    o.primary_view = v;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_DONE && p.observed_k == 4u &&
                  p.need_ledger == 1u && p.need_journal == 1u && p.need_selfdesc == 0u,
              "前缀 4 步且互证一致 ⇒ 计划补副总账/日志头 + S8，observed_k=4");
    o.primary_view.cluster_size = 65536u;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_CANNOT && p.why == D0_ACT_WHY_LEDGER_CONTRADICT &&
                  p.why_field == D0_ACT_FIELD_CLUSTER_SIZE &&
                  p.expect_value == m.cluster_size && p.got_value == 65536u,
              "k=3 互证矛盾（簇大小）⇒ CANNOT(ledger_contradict) 并指明字段");

    /* —— ⑧ 旧 format minor：🟥 选择不顺手升级。 —— */
    mk_view(&m, &v);
    v.format_minor = 0u;   /* STFS_DISK_FORMAT_MINOR_LEGACY */
    o.primary_view = v;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_NOT_SUPPORTED &&
                  p.why == D0_ACT_WHY_OLD_FORMAT_MINOR &&
                  p.why_field == D0_ACT_FIELD_FORMAT_MINOR,
              "旧 format minor ⇒ NOT_SUPPORTED（不在补全里升级）");

    /* —— ⑨ 非前缀：副总账在、主总账不在 ⇒ 掉电产不出这形状。 —— */
    mk_obs_base(&m, &o);
    o.ledger_secondary = D0_OBS_VALID;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_CANNOT && p.why == D0_ACT_WHY_NOT_A_PREFIX,
              "非前缀（副在、主不在）⇒ CANNOT(not_a_prefix)");

    /* —— ⑩ 日志区有未知内容（TOOL）⇒ 不覆盖无法证明为空的区域。 —— */
    mk_obs_base(&m, &o);
    o.boot_primary = D0_OBS_VALID;
    o.journal_head = D0_OBS_BROKEN;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_CANNOT && p.why == D0_ACT_WHY_JOURNAL_UNKNOWN,
              "TOOL 路径 + 日志区未知内容 ⇒ CANNOT(journal_unknown)");

    /* —— ⑪ 完成态（TOOL）：卷头+引导表主副+总账主副+日志头全齐 + marker BEGIN ⇒ 只剩清 marker。 —— */
    mk_obs_base(&m, &o);
    o.boot_primary = D0_OBS_VALID;
    o.boot_secondary = D0_OBS_VALID;
    o.ledger_primary = D0_OBS_VALID;
    o.ledger_secondary = D0_OBS_VALID;
    o.journal_head = D0_OBS_VALID;
    o.vbr_present = D0_OBS_VALID;
    o.selfdesc = D0_OBS_VALID;
    mk_view(&m, &v);
    o.primary_view = v;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_DONE && p.why == D0_ACT_WHY_CLEAR_ONLY &&
                  p.observed_k == 6u && p.clear_marker == 1u &&
                  p.need_ledger == 0u && p.need_journal == 0u && p.need_selfdesc == 0u,
              "全齐（TOOL 6 步前缀）⇒ 只清 marker（不重写任何结构），observed_k=6");

    /* —— ⑫ k=8：marker 已 CLEAR + 自述完整 ⇒ 正常卷。 —— */
    mk_expect(d0_marker_build_clear(pa, &m) == STFS_OK, "前置：CLEAR marker 落扇区");
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_NOOP && p.observed_k == 8u,
              "k=8（CLEAR + 自述完整）⇒ NOOP");

    /* —— ⑬ marker 说 CLEAR、自述却不在 ⇒ 输入自相矛盾。 —— */
    o.selfdesc = D0_OBS_ABSENT;
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_CANNOT && p.why == D0_ACT_WHY_PROOF_MISSING,
              "CLEAR + 无自述 ⇒ CANNOT(proof_missing)");

    /* —— ⑭ 两份 marker 同 seq 不同内容 ⇒ 取哪份都是猜。 —— */
    mk_expect(d0_marker_build(pa, &m) == STFS_OK, "前置：主份重建");
    m.total_sectors += 8u;
    mk_expect(d0_marker_build(pb, &m) == STFS_OK, "前置：备份构造成功");
    m.total_sectors -= 8u;
    mk_obs_base(&m, &o);
    mk_expect(d0_resume_plan(pa, pb, &o, &p) == STFS_OK &&
                  p.action == D0_ACT_CANNOT && p.why == D0_ACT_WHY_MARKER_AMBIGUOUS,
              "两份 marker 同 seq 不同内容 ⇒ CANNOT(marker_ambiguous)");
}

void d0_run_marker(void)
{
    int f0 = mk_fail;

    printf("---- 半格式化意图记录与补全动作（AC-D0.36）----\n");
    mk_case_roundtrip();
    mk_case_tamper();
    mk_case_plan();
    printf("[D0-AC-D0.36] %s checks=%d\n", (mk_fail == f0) ? "PASS" : "FAIL", mk_checks);
}
