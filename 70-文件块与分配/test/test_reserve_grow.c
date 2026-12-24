/*
 * test/test_reserve_grow.c — 包 70（文件块与分配）验收测试
 *
 * 覆盖：AC-70.1 ~ AC-70.9（本文件）+ AC-70.10 / 70.14（test_block.c）
 *       + AC-70.11 / 70.12 / 70.13（test_defrag_reclaim.c）
 *       + AC-70.15 / AC-70.16（test_allocator.c，批 70-F 有状态分配器）。
 * 每条 AC 至少一个正例 + 一个负对照 / 边界。
 * 输出约定：每条 AC 打印一行 `AC-70.x PASS` 或 `AC-70.x FAIL`；
 *           AC-70.9 另打印实测的三个数（已用簇 / 容量簇 / 保留线簇）。
 *
 * 只有测试文件可以包含宿主头（实现源一律不得包含）。
 */

#include <stdio.h>
#include <stdint.h>

#include "stfs_block_alloc.h"

/* 批 70-C 追加：保留线判定入口（实现在 alloc.c）。
 * 公开头若尚未声明，这里给出与定义完全一致的声明以便链接；重复声明在 C 中合法。 */
stfs_blk_status_t stfs_alloc_reserve_check(uint64_t used_clusters,
                                           uint64_t capacity_clusters,
                                           uint64_t request_clusters,
                                           uint8_t  reserve_enabled,
                                           uint8_t *allowed_out);

/* ── 计数与判定 ─────────────────────────────────────────────────── */
static unsigned g_checks = 0u;
static unsigned g_fails  = 0u;

static void chk(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        g_fails++;
        printf("  [fail] %s\n", what);
    }
}

static void verdict(const char *ac, unsigned fails_before)
{
    if (g_fails == fails_before) {
        printf("%s PASS\n", ac);
    } else {
        printf("%s FAIL\n", ac);
    }
}

static void grow_req_zero(stfs_grow_request_t *r)
{
    r->current_bytes          = 0u;
    r->requested_bytes        = 0u;
    r->reserved_bytes         = 0u;
    r->gap_bytes              = 0u;
    r->cluster_size           = 0u;
    r->mode                   = STFS_BLK_WRITE_IN_PLACE_ONLY;
    r->subject                = 0u;
    r->migrate_candidate      = 0u;
    r->has_migrate_candidate  = 0u;
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.1 小文件预留是绝对字节数（≥ 64 KiB），不随文件大小成比例
 * ══════════════════════════════════════════════════════════════════ */
static void case_ac_70_1(void)
{
    unsigned before = g_fails;
    stfs_reserve_info_t tiny;
    stfs_reserve_info_t floor_sz;
    uint32_t cs = 4096u;

    tiny.tier          = STFS_RESERVE_TIER_LARGE;
    tiny.reserve_bytes = 0u;
    floor_sz.tier          = STFS_RESERVE_TIER_LARGE;
    floor_sz.reserve_bytes = 0u;

    chk(stfs_reserve_query(cs, 1u, &tiny) == STFS_BLK_OK, "1B 文件查询应成功");
    chk(stfs_reserve_query(cs, (uint64_t)STFS_SMALL_FILE_LIMIT_BYTES, &floor_sz) == STFS_BLK_OK,
        "64KiB 文件查询应成功");

    chk(tiny.tier == STFS_RESERVE_TIER_SMALL, "1B 文件应落小文件档");
    chk(floor_sz.tier == STFS_RESERVE_TIER_SMALL, "64KiB（上限含）应落小文件档");
    chk(tiny.reserve_bytes >= (uint64_t)STFS_SMALL_FILE_RESERVE_BYTES,
        "小文件预留不得低于 64KiB");
    chk(tiny.reserve_bytes == floor_sz.reserve_bytes,
        "小文件预留是绝对值：1B 与 64KiB 的预留必须相同（不按比例放大）");

    /* 负对照：若预留按文件大小成比例（reserve == file_size），1B 文件的预留会是 1 字节，
       上面两条断言立刻红 —— 这条把"比例式预留"钉死。 */
    chk(tiny.reserve_bytes != 1u, "负对照：预留不得等于文件大小（比例式实现必红）");

    verdict("AC-70.1", before);
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.2 大文件预留至少覆盖文件本身，且按簇大小对齐
 * ══════════════════════════════════════════════════════════════════ */
static void case_ac_70_2(void)
{
    unsigned before = g_fails;
    stfs_reserve_info_t big;
    uint32_t cs = 4096u;
    uint64_t sz = 5u * 1024u * 1024u + 3u;   /* 刻意非簇对齐 */

    big.tier          = STFS_RESERVE_TIER_SMALL;
    big.reserve_bytes = 0u;

    chk(stfs_reserve_query(cs, sz, &big) == STFS_BLK_OK, "大文件查询应成功");
    chk(big.tier == STFS_RESERVE_TIER_LARGE, ">64KiB 应落大文件档");
    chk(big.reserve_bytes >= sz, "大文件预留至少覆盖文件本身");
    chk(big.reserve_bytes % (uint64_t)cs == 0u, "大文件预留按簇大小对齐");

    /* 负对照：若大文件也按小文件那样只给固定 64KiB，上面两条（≥ 文件本身、对齐后覆盖）
       必红。 */
    chk(big.reserve_bytes != (uint64_t)STFS_SMALL_FILE_RESERVE_BYTES,
        "负对照：大文件不得只给 64KiB 固定预留");

    /* 边界 / 入参非法 */
    chk(stfs_reserve_query(0u, sz, &big) == STFS_BLK_ERR_BADARG, "零簇大小应 BADARG");
    chk(stfs_reserve_query(cs, sz, 0) == STFS_BLK_ERR_BADARG, "空输出指针应 BADARG");

    verdict("AC-70.2", before);
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.3 增长档 1：预留内就地扩展
 * ══════════════════════════════════════════════════════════════════ */
static void case_ac_70_3(void)
{
    unsigned before = g_fails;
    stfs_grow_request_t req;
    stfs_grow_result_t  res;

    grow_req_zero(&req);
    req.current_bytes   = 128u * 1024u;
    req.requested_bytes = 160u * 1024u;
    req.reserved_bytes  = 256u * 1024u;
    req.gap_bytes       = 0u;
    req.cluster_size    = 4096u;
    req.mode            = STFS_BLK_WRITE_IN_PLACE_ONLY;
    req.subject         = 7u;

    chk(stfs_grow_eval(&req, &res) == STFS_BLK_OK, "预留内增长应成功");
    chk(res.action == STFS_GROW_IN_PLACE, "预留内应判为就地扩展（档 1）");
    chk(res.migrated == 0u, "就地扩展不得迁移");
    chk(res.subject == 7u, "结果 subject 应等于请求 subject");
    chk(res.new_subject == req.subject, "就地方案主体不变");
    chk(res.new_bytes == req.requested_bytes, "就地方案占用应等于目标");

    /* 边界：目标恰好等于预留 ⇒ 仍在预留内，可就地扩展 */
    req.current_bytes   = 200u * 1024u;
    req.requested_bytes = req.reserved_bytes;
    chk(stfs_grow_eval(&req, &res) == STFS_BLK_OK, "目标 == 预留（边界）应成功");
    chk(res.action == STFS_GROW_IN_PLACE, "目标 == 预留（边界）仍为就地扩展");
    chk(res.new_bytes == req.reserved_bytes, "边界情形占用 == 预留");

    /* 负对照：非增长请求（目标 ≤ 当前）必须被拒绝，不得当成功回报 */
    req.requested_bytes = req.current_bytes;
    chk(stfs_grow_eval(&req, &res) == STFS_BLK_ERR_NOT_GROWING,
        "负对照：目标 == 当前 应 NOT_GROWING");
    req.requested_bytes = req.current_bytes - 1u;
    chk(stfs_grow_eval(&req, &res) == STFS_BLK_ERR_NOT_GROWING,
        "负对照：目标 < 当前 应 NOT_GROWING");

    /* 入参非法 */
    chk(stfs_grow_eval(0, &res) == STFS_BLK_ERR_BADARG, "空请求应 BADARG");
    chk(stfs_grow_eval(&req, 0) == STFS_BLK_ERR_BADARG, "空结果指针应 BADARG");

    verdict("AC-70.3", before);
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.4 增长档 2：预留用尽但间隔足够 ⇒ 占用间隔
 * ══════════════════════════════════════════════════════════════════ */
static void case_ac_70_4(void)
{
    unsigned before = g_fails;
    stfs_grow_request_t req;
    stfs_grow_result_t  res;

    grow_req_zero(&req);
    req.current_bytes   = 128u * 1024u;
    req.requested_bytes = 512u * 1024u;      /* 超出预留 192KiB */
    req.reserved_bytes  = 192u * 1024u;
    req.gap_bytes       = 4u * 1024u * 1024u;
    req.cluster_size    = 4096u;
    req.mode            = STFS_BLK_WRITE_IN_PLACE_ONLY;  /* 不允许迁移，仍应走间隔档 */
    req.subject         = 9u;

    chk(stfs_grow_eval(&req, &res) == STFS_BLK_OK, "预留用尽但间隔足够应成功");
    chk(res.action == STFS_GROW_USE_GAP, "应判为占用间隔（档 2）");
    chk(res.migrated == 0u, "占用间隔不得迁移");
    chk(res.new_subject == req.subject, "占用间隔主体不变");
    chk(res.new_bytes == req.requested_bytes, "占用间隔后占用应等于目标");

    /* 边界：所需增量 = 目标 - 当前，间隔恰好等于该增量 ⇒ 仍应成功（"足够"含等于） */
    req.current_bytes   = 128u * 1024u;
    req.reserved_bytes  = 128u * 1024u;
    req.requested_bytes = 384u * 1024u;      /* 增量 256KiB */
    req.gap_bytes       = 256u * 1024u;
    chk(stfs_grow_eval(&req, &res) == STFS_BLK_OK, "间隔刚好够（边界）应成功");
    chk(res.action == STFS_GROW_USE_GAP, "间隔刚好够（边界）应为占用间隔");

    /* 负对照：间隔差 1 字节 + 禁止迁移 ⇒ 必须报 IN_PLACE_ONLY，不得静默算成功 */
    req.gap_bytes = (256u * 1024u) - 1u;
    chk(stfs_grow_eval(&req, &res) == STFS_BLK_ERR_IN_PLACE_ONLY,
        "负对照：间隔差 1 字节 应 IN_PLACE_ONLY");
    /* 负对照：完全没有间隔 + 禁止迁移 ⇒ 同样拒绝 */
    req.gap_bytes = 0u;
    chk(stfs_grow_eval(&req, &res) == STFS_BLK_ERR_IN_PLACE_ONLY,
        "负对照：无间隔 + 禁迁移 应 IN_PLACE_ONLY");

    verdict("AC-70.4", before);
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.5 增长档 3：间隔不足且允许迁移 ⇒ 迁移；否则明确拒绝
 * ══════════════════════════════════════════════════════════════════ */
static void case_ac_70_5(void)
{
    unsigned before = g_fails;
    stfs_grow_request_t req;
    stfs_grow_result_t  res;

    grow_req_zero(&req);
    req.current_bytes        = 1u * 1024u * 1024u;
    req.requested_bytes      = 1u * 1024u * 1024u + 64u * 1024u;
    req.reserved_bytes       = 1u * 1024u * 1024u;
    req.gap_bytes            = 0u;
    req.cluster_size         = 4096u;
    req.mode                 = STFS_BLK_WRITE_ALLOW_MIGRATION;
    req.subject              = 21u;
    req.migrate_candidate    = 22u;
    req.has_migrate_candidate = 1u;

    chk(stfs_grow_eval(&req, &res) == STFS_BLK_OK, "间隔不足 + 允许迁移应成功");
    chk(res.action == STFS_GROW_MIGRATE, "应判为迁移（档 3）");
    chk(res.migrated == 1u, "迁移标志应为 1");
    chk(res.subject == 21u, "迁前 subject 应等于请求 subject");
    chk(res.new_subject == 22u, "迁后 subject 应等于候选");
    chk(res.new_bytes == req.requested_bytes, "迁移后占用应等于目标");

    /* 负对照 1：禁止迁移 ⇒ 不得自行升级为迁移，必须报 IN_PLACE_ONLY */
    req.mode = STFS_BLK_WRITE_IN_PLACE_ONLY;
    chk(stfs_grow_eval(&req, &res) == STFS_BLK_ERR_IN_PLACE_ONLY,
        "负对照：禁迁移 + 间隔不足 应 IN_PLACE_ONLY（不得自行升级）");

    /* 负对照 2：允许迁移但没给候选 ⇒ 明确报 NO_TARGET，不假装迁成功 */
    req.mode = STFS_BLK_WRITE_ALLOW_MIGRATION;
    req.has_migrate_candidate = 0u;
    chk(stfs_grow_eval(&req, &res) == STFS_BLK_ERR_NO_TARGET,
        "负对照：无迁移候选 应 NO_TARGET");

    /* 边界：无候选但间隔足够 ⇒ 仍走间隔档（档 2 优先于档 3），不该报 NO_TARGET */
    req.gap_bytes = 64u * 1024u;
    chk(stfs_grow_eval(&req, &res) == STFS_BLK_OK, "无候选但间隔足够应成功");
    chk(res.action == STFS_GROW_USE_GAP, "无候选但间隔足够应走间隔档");

    verdict("AC-70.5", before);
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.6 删除即时回报：只写一次主体状态，规模无关
 * ══════════════════════════════════════════════════════════════════ */
static void case_ac_70_6(void)
{
    unsigned before = g_fails;
    /* D-70 严格化后：状态槽的**取值由调用方（包 40 侧）给出**，本包不拥有其词汇。
       下面用"0 = 允许删除 / 1 = 待回收"这组**调用方取值**驱动；
       用例后半段故意换成另一组取值（7 → 9）来证明本包**确实不解释取值**。 */
    uint32_t slot = 0u;
    stfs_blk_subject_slot_t sslot;
    stfs_delete_request_t dreq;
    stfs_delete_result_t  dres;

    sslot.state  = &slot;
    sslot.expect = 0u;
    sslot.mark   = 1u;

    dreq.subject         = 3u;
    dreq.extents_pending = 1000000u;   /* 规模很大也不影响即时步骤的工作量 */
    dreq.state_slot      = &sslot;

    chk(stfs_delete_mark(&dreq, &dres) == STFS_BLK_OK, "删除即时标记应成功");
    chk(dres.marked == 1u, "应回报已标记");
    chk(dres.subject == 3u, "结果 subject 应为 3");
    chk(dres.extents_pending == 1000000u, "待回收 extent 数应原样记账，不得丢失 / 截断");
    chk(slot == 1u, "状态槽应被写成调用方给出的 mark");

    /* 规模无关：pending 从 10^6 变成 1，即时步骤语义不变（结果字段如实带出） */
    slot = 0u;
    dreq.extents_pending = 1u;
    dreq.subject         = 4u;
    chk(stfs_delete_mark(&dreq, &dres) == STFS_BLK_OK, "小规模删除同样应成功");
    chk(dres.extents_pending == 1u, "小规模待回收数应原样带出");

    /* 负对照 1：重复删除（取值已非 expect）必须报 STATE，且不得改写状态槽 */
    chk(stfs_delete_mark(&dreq, &dres) == STFS_BLK_ERR_STATE,
        "负对照：重复删除 应 STATE");
    chk(slot == 1u, "负对照：重复删除不得改写状态槽");

    /* 负对照 2：没有状态槽 / 槽指针为空 ⇒ 明确报错，绝不假装已删除 */
    dreq.state_slot = 0;
    chk(stfs_delete_mark(&dreq, &dres) == STFS_BLK_ERR_BADARG,
        "负对照：无状态槽 应 BADARG");
    {
        stfs_blk_subject_slot_t empty;
        empty.state  = 0;
        empty.expect = 0u;
        empty.mark   = 1u;
        dreq.state_slot = &empty;
        chk(stfs_delete_mark(&dreq, &dres) == STFS_BLK_ERR_BADARG,
            "负对照：槽结构在但字段为空 应 BADARG");
    }
    chk(stfs_delete_mark(0, &dres) == STFS_BLK_ERR_BADARG, "空请求应 BADARG");

    /* 取值不可知性（D-70 的"有牙"用例）：换成 7 → 9 这组完全不同的调用方取值，
       本包必须**照写**。若哪天本包又自造/内建了一套取值，这条会立刻红。 */
    {
        uint32_t odd = 7u;
        stfs_blk_subject_slot_t oslot;
        oslot.state  = &odd;
        oslot.expect = 7u;
        oslot.mark   = 9u;
        dreq.state_slot      = &oslot;
        dreq.subject         = 5u;
        dreq.extents_pending = 0u;
        chk(stfs_delete_mark(&dreq, &dres) == STFS_BLK_OK, "调用方自有取值 7→9 应成功");
        chk(odd == 9u, "状态槽必须写成调用方的 mark（本包不解释取值）");
        chk(stfs_delete_mark(&dreq, &dres) == STFS_BLK_ERR_STATE,
            "负对照：7→9 之后再删应 STATE（比对的是 expect 而非内建常量）");
    }

    verdict("AC-70.6", before);
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.7 按 extent 批量回收：批次数 == extent 数 ≪ 簇数
 * ══════════════════════════════════════════════════════════════════ */
static unsigned g_sink_calls    = 0u;
static uint64_t g_sink_clusters = 0u;
static int      g_sink_fail     = 0;

static stfs_blk_status_t test_sink(void *ctx,
                                   uint64_t first_cluster,
                                   uint64_t cluster_count)
{
    (void)ctx;
    (void)first_cluster;
    g_sink_calls++;
    g_sink_clusters += cluster_count;
    if (g_sink_fail != 0) {
        return STFS_BLK_ERR_SINK;
    }
    return STFS_BLK_OK;
}

static void case_ac_70_7(void)
{
    unsigned before = g_fails;
    stfs_reclaim_extent_t exts[3];
    stfs_reclaim_request_t rreq;
    stfs_reclaim_result_t  rres;

    exts[0].first_cluster = 10u;  exts[0].cluster_count = 4u;
    exts[1].first_cluster = 100u; exts[1].cluster_count = 1u;
    exts[2].first_cluster = 500u; exts[2].cluster_count = 200u;

    rreq.subject          = 55u;
    rreq.extents          = exts;
    rreq.extent_count     = 3u;
    rreq.pad              = 0u;
    rreq.cluster_capacity = 4096u;
    rreq.sink             = test_sink;
    rreq.sink_ctx         = 0;

    g_sink_calls = 0u;
    g_sink_clusters = 0u;
    g_sink_fail = 0;

    chk(stfs_reclaim_extents(&rreq, &rres) == STFS_BLK_OK, "批量回收应成功");
    chk(rres.batches == 3u, "批次数应等于 extent 数（3）");
    chk(rres.clusters_total == 205u, "覆盖簇总数应为 4+1+200 = 205");
    chk(g_sink_calls == 3u, "落地钩子应恰好被调用 3 次");
    chk(rres.batches != rres.clusters_total,
        "负对照：批次数不得退化成簇数（逐簇实现必红）");

    /* 负对照：某个 extent 越界 ⇒ 一次落地都不发（无部分生效） */
    exts[1].first_cluster = 4095u;
    exts[1].cluster_count = 2u;      /* 4095 + 2 > 4096 */
    g_sink_calls = 0u;
    chk(stfs_reclaim_extents(&rreq, &rres) == STFS_BLK_ERR_RANGE,
        "负对照：越界 extent 应 RANGE");
    chk(g_sink_calls == 0u, "负对照：越界时不得发出任何落地调用");
    exts[1].first_cluster = 100u;
    exts[1].cluster_count = 1u;

    /* 负对照：空 extent（簇数 0）不是 extent ⇒ BADARG，不静默跳过 */
    exts[2].cluster_count = 0u;
    chk(stfs_reclaim_extents(&rreq, &rres) == STFS_BLK_ERR_BADARG,
        "负对照：簇数 0 的 extent 应 BADARG");
    exts[2].cluster_count = 200u;

    /* 负对照：钩子报落地失败 ⇒ 原样透传 SINK，不报假成功 */
    g_sink_fail = 1;
    chk(stfs_reclaim_extents(&rreq, &rres) == STFS_BLK_ERR_SINK,
        "负对照：钩子落地失败 应 SINK");
    g_sink_fail = 0;

    /* 边界：空主体（extent 数 0）应成功，批次数与簇数均为 0 */
    rreq.extent_count = 0u;
    chk(stfs_reclaim_extents(&rreq, &rres) == STFS_BLK_OK, "空主体应成功");
    chk(rres.batches == 0u && rres.clusters_total == 0u,
        "空主体批次数与覆盖簇数均为 0");

    /* 负对照：没有落地钩子 ⇒ 明确报错，不假装回收完成 */
    rreq.extent_count = 3u;
    rreq.sink = 0;
    chk(stfs_reclaim_extents(&rreq, &rres) == STFS_BLK_ERR_BADARG,
        "负对照：无落地钩子 应 BADARG");
    chk(stfs_reclaim_extents(0, &rres) == STFS_BLK_ERR_BADARG, "空请求应 BADARG");

    verdict("AC-70.7", before);
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.8 延迟释放状态机 + 分配只从"空闲"取
 * ══════════════════════════════════════════════════════════════════ */
static void case_ac_70_8(void)
{
    unsigned before = g_fails;
    stfs_cluster_state_t st[8];
    stfs_release_request_t rl;
    stfs_release_result_t  rres;
    stfs_alloc_pick_request_t preq;
    stfs_alloc_pick_result_t  pres;
    uint8_t usable;

    st[0] = STFS_CLUSTER_DELAYED;
    st[1] = STFS_CLUSTER_DELAYED;
    st[2] = STFS_CLUSTER_USED;
    st[3] = STFS_CLUSTER_FREE;
    st[4] = STFS_CLUSTER_DELAYED;
    st[5] = STFS_CLUSTER_USED;
    st[6] = STFS_CLUSTER_USED;
    st[7] = STFS_CLUSTER_DELAYED;

    rl.states        = st;
    rl.state_count   = 8u;
    rl.first_cluster = 0u;
    rl.cluster_count = 2u;
    rl.release_safe  = 1u;
    rl.pad[0] = 0u; rl.pad[1] = 0u; rl.pad[2] = 0u; rl.pad[3] = 0u;
    rl.pad[4] = 0u; rl.pad[5] = 0u; rl.pad[6] = 0u;

    chk(stfs_delayed_release(&rl, &rres) == STFS_BLK_OK, "释放条件满足应放行");
    chk(rres.first_cluster == 0u, "结果首簇号应为 0");
    chk(rres.released_clusters == 2u, "应放出 2 个簇");
    chk(st[0] == STFS_CLUSTER_FREE && st[1] == STFS_CLUSTER_FREE,
        "区间内簇应全部转为空闲");

    /* 负对照 1：释放条件未满足 ⇒ 一个簇都不放，状态表一字未改 */
    st[0] = STFS_CLUSTER_DELAYED;
    st[1] = STFS_CLUSTER_DELAYED;
    rl.release_safe = 0u;
    chk(stfs_delayed_release(&rl, &rres) == STFS_BLK_ERR_NOT_RELEASABLE,
        "负对照：条件未满足 应 NOT_RELEASABLE");
    chk(st[0] == STFS_CLUSTER_DELAYED && st[1] == STFS_CLUSTER_DELAYED,
        "负对照：条件未满足时不得改动任何簇状态");

    /* 负对照 2：区间混入非"延迟释放"簇 ⇒ STATE，且整段一个都不放 */
    rl.release_safe  = 1u;
    rl.first_cluster = 3u;
    rl.cluster_count = 2u;           /* FREE + DELAYED */
    chk(stfs_delayed_release(&rl, &rres) == STFS_BLK_ERR_STATE,
        "负对照：混入非延迟释放簇 应 STATE");
    chk(st[4] == STFS_CLUSTER_DELAYED, "负对照：失败时后段簇不得被提前释放");
    chk(st[3] == STFS_CLUSTER_FREE, "空闲簇保持空闲");

    /* 负对照 3：区间越界 ⇒ RANGE，不截断、不部分生效 */
    rl.first_cluster = 7u;
    rl.cluster_count = 2u;
    chk(stfs_delayed_release(&rl, &rres) == STFS_BLK_ERR_RANGE, "尾簇越界应 RANGE");
    rl.first_cluster = 8u;
    rl.cluster_count = 1u;
    chk(stfs_delayed_release(&rl, &rres) == STFS_BLK_ERR_RANGE, "首簇越界应 RANGE");

    /* 分配侧判定：只有"空闲"可被新写入占用 */
    usable = 9u;
    chk(stfs_alloc_cluster_usable(STFS_CLUSTER_FREE, &usable) == STFS_BLK_OK && usable == 1u,
        "空闲簇可用于新写入");
    usable = 9u;
    chk(stfs_alloc_cluster_usable(STFS_CLUSTER_DELAYED, &usable) == STFS_BLK_OK && usable == 0u,
        "负对照：延迟释放簇不得用于新写入");
    usable = 9u;
    chk(stfs_alloc_cluster_usable(STFS_CLUSTER_USED, &usable) == STFS_BLK_OK && usable == 0u,
        "已用簇不得用于新写入");
    chk(stfs_alloc_cluster_usable(STFS_CLUSTER_FREE, 0) == STFS_BLK_ERR_BADARG,
        "空输出指针应 BADARG");
    usable = 7u;
    chk(stfs_alloc_cluster_usable((stfs_cluster_state_t)7, &usable) == STFS_BLK_ERR_BADARG,
        "负对照：未知状态应 BADARG（不猜成空闲）");
    chk(usable == 7u, "未知状态下不得改写输出");

    /* 分配选点：从起点起跳过 已用 / 延迟释放，只命中空闲 */
    preq.states        = st;
    preq.state_count   = 8u;
    preq.start_cluster = 0u;
    pres.cluster = 999u;
    pres.scanned = 0u;
    chk(stfs_alloc_pick(&preq, &pres) == STFS_BLK_OK, "应从 0 号起扫到空闲簇");
    chk(pres.cluster == 3u, "第一个空闲簇是 3 号");
    chk(pres.scanned == 4u, "自 0 号起共扫过 4 个簇才命中");

    /* 负对照：从 4 号起（4=延迟释放、5/6=已用、7=延迟释放）扫不到空闲 */
    preq.start_cluster = 4u;
    pres.cluster = 999u;
    chk(stfs_alloc_pick(&preq, &pres) == STFS_BLK_ERR_NO_FREE,
        "负对照：无空闲簇应 NO_FREE");
    chk(pres.cluster == 999u, "负对照：失败时不得写结果区（不返回伪造簇号）");

    /* 负对照：起点已在簇空间之外 */
    preq.start_cluster = 8u;
    chk(stfs_alloc_pick(&preq, &pres) == STFS_BLK_ERR_NO_FREE, "起点越界应 NO_FREE");

    verdict("AC-70.8", before);
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.9 常规写入不占用紧急保留；达 95% 时返回 NO_SPACE
 *
 * 口径（规范原文 + 常见坑 6）：
 *   紧急保留 = ceil(容量簇数 × 5 / 100)，常规写入**不得**占用；
 *   常规写入可用上限 = 容量簇数 − 紧急保留 == 容量的 95%（向下取整）；
 *   分配**前**检查：used + request > 上限 ⇒ NO_SPACE（本包以既有错误码
 *   STFS_BLK_ERR_NO_FREE 表达 NO_SPACE 语义）。
 *   5% 是规范给定的策略参数，不是簇 / 块几何常量（几何归包 30）。
 * ══════════════════════════════════════════════════════════════════ */
static void case_ac_70_9(void)
{
    unsigned before = g_fails;
    uint64_t cap = 1000u;      /* 容量簇数（由调用方 / 包 30 给出，本包不定义几何） */
    uint64_t reserve;          /* 保留线簇数 */
    uint64_t limit;            /* 常规写入可用上限簇数 */
    uint64_t used;
    uint8_t  allowed;
    stfs_blk_status_t st;

    /* 保留线 = ceil(cap × 5 / 100)；取 1000 簇 ⇒ 恰好落在 95% 整点上。 */
    reserve = (cap * 5u + 99u) / 100u;
    limit   = cap - reserve;

    chk(reserve == 50u, "1000 簇容量的保留线应为 50 簇（5%）");
    chk(limit == 950u, "常规写入可用上限应为 950 簇（95%）");

    /* ① 未达保留线：940 + 10 == 950 == limit ⇒ 允许 */
    allowed = 9u;
    st = stfs_alloc_reserve_check(940u, cap, 10u, 1u, &allowed);
    chk(st == STFS_BLK_OK, "未触及保留线应成功");
    chk(allowed == 1u, "未触及保留线应允许");

    /* ② 临界点：941 + 10 == 951 > 950 ⇒ NO_SPACE，且 nowhere 部分生效 */
    used = 941u;
    allowed = 9u;
    st = stfs_alloc_reserve_check(used, cap, 10u, 1u, &allowed);
    chk(st == STFS_BLK_ERR_NO_FREE, "越过保留线应 NO_SPACE（以 NO_FREE 表达）");
    chk(allowed == 0u, "越过保留线应明确不允许");

    /* ③ 逐簇逼近边界：949+1 == 950 允许；950+1 == 951 拒绝 ⇒ "最多用到 95%" */
    allowed = 9u;
    chk(stfs_alloc_reserve_check(949u, cap, 1u, 1u, &allowed) == STFS_BLK_OK && allowed == 1u,
        "949+1 == 950（边界）应允许");
    allowed = 9u;
    chk(stfs_alloc_reserve_check(950u, cap, 1u, 1u, &allowed) == STFS_BLK_ERR_NO_FREE
            && allowed == 0u,
        "950+1 == 951（边界）应 NO_SPACE");

    /* ④ 一次跨线的大请求：900 + 100 == 1000 > 950 ⇒ NO_SPACE（保留区不被常规写入占用） */
    allowed = 9u;
    chk(stfs_alloc_reserve_check(900u, cap, 100u, 1u, &allowed) == STFS_BLK_ERR_NO_FREE,
        "一次跨过保留线也应 NO_SPACE");
    /* ⑤ 正好把常规区用满的请求：850 + 100 == 950 ⇒ 允许 */
    allowed = 9u;
    chk(stfs_alloc_reserve_check(850u, cap, 100u, 1u, &allowed) == STFS_BLK_OK && allowed == 1u,
        "850+100 == 950（边界）应允许");

    /* ★ 负对照（必须有牙）：把"紧急保留不可被常规写入占用"这条**去掉** ——
     * 用等价入口 reserve_enabled = 0 关掉保留 —— 同一个请求必须被放行。
     * 它为什么会红：主路径断言的正是 941+10 ⇒ NO_SPACE；若实现真的忽略了保留线
     * （或把保留也算进常规可用空间），那么同一组入参在"无保留"配置下返回 OK，
     * 主路径那条断言就会立刻失败 ⇒ 本用例红。即：本用例的结果对"是否真的检查了保留线"敏感。 */
    allowed = 9u;
    st = stfs_alloc_reserve_check(941u, cap, 10u, 0u, &allowed);
    chk(st == STFS_BLK_OK, "负对照：关掉保留后同一请求应放行（否则本用例失去牙）");
    chk(allowed == 1u, "负对照：关掉保留后应允许");
    /* 关掉保留后可以一路用到容量线 1000 ⇒ 差别确实来自保留线，不是别的原因 */
    allowed = 9u;
    chk(stfs_alloc_reserve_check(990u, cap, 10u, 0u, &allowed) == STFS_BLK_OK && allowed == 1u,
        "负对照：无保留时 990+10 == 容量 应允许");

    /* 入参非法：零容量 / 已用超容量 / 布尔非 0-1 / 空输出指针（失败不写结果区） */
    allowed = 9u;
    chk(stfs_alloc_reserve_check(0u, 0u, 1u, 1u, &allowed) == STFS_BLK_ERR_BADARG,
        "零容量应 BADARG");
    chk(stfs_alloc_reserve_check(1001u, cap, 1u, 1u, &allowed) == STFS_BLK_ERR_BADARG,
        "已用超容量应 BADARG");
    chk(stfs_alloc_reserve_check(0u, cap, 1u, 2u, &allowed) == STFS_BLK_ERR_BADARG,
        "reserve_enabled 非 0/1 应 BADARG");
    chk(stfs_alloc_reserve_check(0u, cap, 1u, 1u, 0) == STFS_BLK_ERR_BADARG,
        "空输出指针应 BADARG");

    /* 结果行：打印实测的三个数（已用簇 / 容量簇 / 保留线簇） */
    if (g_fails == before) {
        printf("AC-70.9 PASS (used=%llu cap=%llu reserve=%llu)\n",
               (unsigned long long)used,
               (unsigned long long)cap,
               (unsigned long long)reserve);
    } else {
        printf("AC-70.9 FAIL (used=%llu cap=%llu reserve=%llu)\n",
               (unsigned long long)used,
               (unsigned long long)cap,
               (unsigned long long)reserve);
    }
}


/* 本包其它测试文件提供的具名入口（框架把 SPEC.tests 链成一个可执行文件，
 * 全包只能有一个 main —— 这里就是那个 main，按顺序调用各文件入口）。 */
int stfs_run_block_tests(void);
int stfs_run_defrag_reclaim_tests(void);
/* 2026-12-14：公共入参的加性尺寸下限一组（在 defrag_reclaim 那个入口里跑，条数同样不许漏报）。 */
unsigned stfs_opts_min_checks(void);
int stfs_run_alloc_state_tests(void);
/* 批 70-F 的检查条数由那个文件自己数（本运行器的 `checks=` 不得漏报）。 */
unsigned stfs_alloc_state_checks(void);
/* B10 追加：搬动脚印那一组同样自己数（新增检查不得在 `checks=` 里漏报）。 */
unsigned stfs_b10_footprint_checks(void);
/* WP2.2：到期驱动器（cooling sweeper）一组同样自己数（同规：新判据不许在 `checks=` 里隐形）。 */
int stfs_run_cooling_tests(void);
unsigned stfs_cooling_checks(void);

int main(void)
{
    printf("== 包 70 验收测试：AC-70.1 ~ AC-70.16 ==\n");

    case_ac_70_1();
    case_ac_70_2();
    case_ac_70_3();
    case_ac_70_4();
    case_ac_70_5();
    case_ac_70_6();
    case_ac_70_7();
    case_ac_70_8();
    case_ac_70_9();

    g_fails += (unsigned)stfs_run_block_tests();
    g_fails += (unsigned)stfs_run_defrag_reclaim_tests();
    /* 批 70-F：先跑，再取检查条数并入总数。
     *
     * 顺序是判据的一部分：`stfs_alloc_state_checks()` 返回的是那个文件**已累计**的检查数，
     * 在跑之前取会把本组自己的检查全部漏报（实测：J2 那组 20 余条一条都没进 `checks=`）。
     * 漏报的后果不是"少打印一个数字"——是"新加的判据没人看得见它跑过"。 */
    g_fails += (unsigned)stfs_run_alloc_state_tests();
    g_checks += stfs_alloc_state_checks();
    /* B10：搬动脚印一组（在 `stfs_run_defrag_reclaim_tests()` 里跑）的检查条数同规并入。 */
    g_checks += stfs_b10_footprint_checks();
    /* 2026-12-14：加性尺寸下限一组（同上：先跑再取条数）。 */
    g_checks += stfs_opts_min_checks();
    /* WP2.2：到期驱动器 —— 先跑再取条数（顺序是判据的一部分，理由同上）。 */
    g_fails += (unsigned)stfs_run_cooling_tests();
    g_checks += stfs_cooling_checks();

    printf("checks=%u fails=%u\n", (unsigned)g_checks, (unsigned)g_fails);
    if (g_fails != 0u) {
        printf("RESULT FAIL\n");
        return 1;
    }
    printf("RESULT OK\n");
    return 0;
}
