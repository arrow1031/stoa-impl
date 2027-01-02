/*
 * test/test_allocator.c — 包 70 批 70-F 用例（AC-70.15 有状态分配器 / AC-70.16 保留语义）
 *
 * 本文件**不提供 main**：唯一运行器在 test_reserve_grow.c。
 * 这里提供两个入口：
 *   - `stfs_run_alloc_state_tests()` 跑 70.15 / 70.16，打印 `AC-70.x PASS/FAIL`（带实测数字），
 *     返回**失败条数**（0 = 全过）；
 *   - `stfs_alloc_state_checks()` 返回本文件的检查条数（让运行器的 `checks=` 不漏报）。
 *
 * 判据的牙（每条 AC 都配会红的负对照，故意让"漏实现"当场变红）：
 *   AC-70.15：seal 前 reserve 必须 NOT_READY（少这道闸门必红）；
 *             坏道判据命中的空闲簇 seal 后必须报已用（不看判据 ⇒ 数字对不上）；
 *             判据"查不到"且未授权 ⇒ seal 必须 BAD_CLUSTER **且一字不改**（把未知当好 ⇒ 必红）；
 *             重复释放 / 释放非本会话区间 ⇒ NOT_HELD（静默成功 ⇒ 计数漂移 ⇒ 必红）；
 *             运行期变成坏簇的候选必须不发且记账（忽略判据 ⇒ 返回簇号 ⇒ 必红）。
 *   AC-70.16：hold 的区间 states 必须报**已用**且 reserve 必须跳过它（漏一个 ⇒ 必红）；
 *             与本会话已发区间重叠必须 OVERLAP 且不部分生效；
 *             重建(已用) → hold(RECLAIM) → unhold 必须可用、不重复计数、且放回后能被复用。
 *
 * 纪律：本文件在 test/ 内，允许使用 <stdio.h>；无动态分配；无运行期断言。
 */

#include <stdio.h>
#include <stdint.h>

#include "../stfs_block_alloc.h"
#include "../alloc_internal.h"

/* ── 测试几何（全部由调用方给出：本包不定义几何常量） ─────────────────── */
#define TA_FIRST 100u   /* 可分配区首簇号（绝对簇号） */
#define TA_TOTAL 64u    /* 可分配区簇总数 */

#define TA_SCRATCH_BYTES STFS_BLK_ALLOC_SCRATCH_BYTES((uint64_t)TA_TOTAL)

static uint8_t  g_scratch[TA_SCRATCH_BYTES];
static uint64_t g_ctx_words[128];   /* 上下文存储：8 字节对齐（判据要求"8 的倍数"） */
#define TA_CTX ((stfs_blk_alloc_ctx_t *)(void *)g_ctx_words)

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

static void ta_verdict(const char *ac, unsigned fails_before)
{
    printf("%s %s\n", ac, (g_fails == fails_before) ? "PASS" : "FAIL");
}

/* ── 坏道判据替身（R2 的注入点）：可配置 好 / 某区间坏 / 一律查不到 ───── */
typedef struct ta_bad_cfg {
    uint64_t first;    /* 坏道区间（绝对簇号）起点 */
    uint64_t count;    /* 0 = 该区间不存在 */
    uint8_t  unknown;  /* 1 = 判据一律回"查不到"（模拟 30 层位图不可用） */
    uint64_t calls;    /* 被问了几次（判据必须真的被问过） */
} ta_bad_cfg_t;

static ta_bad_cfg_t g_bad;

static uint8_t ta_bad_fn(void *cookie, uint64_t cluster, uint8_t *out_bad)
{
    (void)cookie;
    g_bad.calls += 1u;
    if (out_bad == NULL) {
        return 0u;
    }
    *out_bad = 0u;
    if (g_bad.unknown != 0u) {
        return 0u;                      /* 查不到：调用方不得当"好" */
    }
    if (g_bad.count != 0u) {
        if (cluster >= g_bad.first && cluster < g_bad.first + g_bad.count) {
            *out_bad = 1u;
        }
    }
    return 1u;
}

static void ta_zero(void *p, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++) {
        ((uint8_t *)p)[i] = 0u;
    }
}

/* 选项装配：保留位一律显式置 0（判据：不认的位不猜）。 */
static void ta_opts(stfs_blk_alloc_options_t *o, uint32_t flags, uint8_t use_oracle)
{
    ta_zero(o, (uint32_t)sizeof(*o));
    o->struct_size = (uint32_t)sizeof(*o);
    o->total_clusters = (uint64_t)TA_TOTAL;
    o->first_cluster = (uint64_t)TA_FIRST;
    o->cluster_size = 4096u;
    o->scratch = g_scratch;
    o->scratch_bytes = (uint32_t)TA_SCRATCH_BYTES;
    o->flags = flags;
    o->rebuild_epoch = 1234u;           /* R8：代次由调用方给，本包只带出 */
    o->is_bad_cluster = (use_oracle != 0u) ? ta_bad_fn : NULL;
    o->bad_cookie = &g_bad;
}

static int ta_init(uint32_t flags, uint8_t use_oracle)
{
    stfs_blk_alloc_options_t o;
    ta_opts(&o, flags, use_oracle);
    return (int)stfs_blk_alloc_init(TA_CTX, &o);
}

/** 独立重数"非空闲"簇数：与 space 报的数对不上就让等式判据变红。 */
static uint64_t ta_count_used(void)
{
    stfs_cluster_state_t st[TA_TOTAL];
    uint64_t i;
    uint64_t used = 0u;

    if (stfs_blk_alloc_states(TA_CTX, TA_FIRST, TA_TOTAL, st) != STFS_BLK_OK) {
        return (uint64_t)-1;
    }
    for (i = 0u; i < (uint64_t)TA_TOTAL; i++) {
        if (st[i] != STFS_CLUSTER_FREE) {
            used += 1u;
        }
    }
    return used;
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.15 有状态分配器：重建记账 → seal 自查 → 分配 / 归还（R1/R2/R5/R6/R7/R8）
 * ══════════════════════════════════════════════════════════════════ */
static int test_ac70_15(void)
{
    stfs_blk_alloc_options_t o;
    stfs_blk_alloc_diag_t dg;
    stfs_cluster_state_t st[TA_TOTAL];
    uint64_t used = 0u;
    uint64_t total = 0u;
    uint64_t at = 0u;
    unsigned before = g_fails;

    ta_zero(&g_bad, (uint32_t)sizeof(g_bad));
    ta_zero(g_scratch, (uint32_t)TA_SCRATCH_BYTES);
    ta_zero(g_ctx_words, (uint32_t)sizeof(g_ctx_words));
    ta_opts(&o, 0u, 1u);

    /* 上下文大小契约：非零、8 的倍数、与选项无关（不猜、不崩） */
    chk(stfs_blk_alloc_ctx_bytes(&o) > 0u, "上下文字节数应大于 0");
    chk((stfs_blk_alloc_ctx_bytes(&o) % 8u) == 0u, "上下文字节数应是 8 的倍数");
    chk(stfs_blk_alloc_ctx_bytes(&o) <= (uint64_t)sizeof(g_ctx_words),
        "本用例给的上下文存储不得小于 ctx_bytes（否则用例自身无效）");
    chk(stfs_blk_alloc_ctx_bytes(NULL) == stfs_blk_alloc_ctx_bytes(&o),
        "ctx_bytes 与选项无关：空选项给同一数值");

    /* init 入参判据：伪造 / 半填选项一律明确报错，绝不用默认值兜底 */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "合法选项应 init 成功");
    chk(stfs_blk_alloc_init(NULL, &o) == STFS_BLK_ERR_BADARG, "空上下文应 BADARG");
    chk(stfs_blk_alloc_init(TA_CTX, NULL) == STFS_BLK_ERR_BADARG, "空选项应 BADARG");
    ta_opts(&o, 0u, 1u); o.struct_size = 8u;
    chk(stfs_blk_alloc_init(TA_CTX, &o) == STFS_BLK_ERR_BADARG,
        "struct_size 不符应 BADARG（跨单元契约不许大概齐）");
    ta_opts(&o, 0u, 1u); o.reserved1 = 1u;
    chk(stfs_blk_alloc_init(TA_CTX, &o) == STFS_BLK_ERR_BADARG, "保留位非 0 应 BADARG");
    ta_opts(&o, 0u, 1u); o.flags = 0x80000000u;
    chk(stfs_blk_alloc_init(TA_CTX, &o) == STFS_BLK_ERR_BADARG, "未知旗标应 BADARG");
    ta_opts(&o, 0u, 1u); o.total_clusters = 0u;
    chk(stfs_blk_alloc_init(TA_CTX, &o) == STFS_BLK_ERR_BADARG, "零容量应 BADARG（不猜默认）");
    ta_opts(&o, 0u, 1u); o.cluster_size = 0u;
    chk(stfs_blk_alloc_init(TA_CTX, &o) == STFS_BLK_ERR_BADARG, "零簇大小应 BADARG（不猜默认）");
    ta_opts(&o, 0u, 1u); o.scratch = NULL;
    chk(stfs_blk_alloc_init(TA_CTX, &o) == STFS_BLK_ERR_NO_SCRATCH, "缺 scratch 应 NO_SCRATCH");
    ta_opts(&o, 0u, 1u); o.scratch_bytes = (uint32_t)(TA_SCRATCH_BYTES - 1u);
    chk(stfs_blk_alloc_init(TA_CTX, &o) == STFS_BLK_ERR_NO_SCRATCH,
        "scratch 少一字节应 NO_SCRATCH（存储交还调用方，不自己分配）");
    ta_opts(&o, 0u, 1u); o.first_cluster = (uint64_t)-1 - 8u;
    chk(stfs_blk_alloc_init(TA_CTX, &o) == STFS_BLK_ERR_BADARG, "区域末端回绕应 BADARG");

    /* R7：seal 之前不得发簇（"先重建后分配"的唯一闸门） */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "重新 init 应成功");
    chk(stfs_blk_alloc_reserve(TA_CTX, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_ERR_NOT_READY, "seal 之前 reserve 必须 NOT_READY（少这道闸门必红）");
    chk(stfs_blk_alloc_release(TA_CTX, TA_FIRST, 1u) == STFS_BLK_ERR_NOT_READY,
        "seal 之前 release 必须 NOT_READY");
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST, 1u, STFS_BLK_ALLOC_PURPOSE_RECLAIM) ==
        STFS_BLK_ERR_NOT_READY, "seal 之前 hold 必须 NOT_READY");

    /* 重建记账：越界 / 重叠 / 零簇数都必须报错且不部分生效 */
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST, 10u) == STFS_BLK_OK, "合法记账应成功");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST + 5u, 3u) == STFS_BLK_ERR_OVERLAP,
        "与已有占用重叠必须 OVERLAP（静默合并 = 两个权威）");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST - 1u, 1u) == STFS_BLK_ERR_RANGE,
        "首簇越界应 RANGE");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST, (uint64_t)TA_TOTAL + 1u) ==
        STFS_BLK_ERR_RANGE, "尾簇越界应 RANGE（不截断）");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST, 0u) == STFS_BLK_ERR_RANGE,
        "零簇数记账应 RANGE");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK &&
        used == 10u && total == (uint64_t)TA_TOTAL,
        "失败不得部分生效：已用仍应是 10 / 64");

    /* seal：R6 守恒 + R8 代次 + 坏簇标为已用（判据必须真的被问） */
    g_bad.first = TA_FIRST + 20u;
    g_bad.count = 4u;                  /* 绝对 [120,124) 报"含坏簇" */
    g_bad.unknown = 0u;
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "有效判据下 seal 应成功");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_ERR_STATE, "重复 seal 应 STATE（不静默成功）");
    chk(stfs_blk_alloc_diag(TA_CTX, &dg) == STFS_BLK_OK, "diag 应成功");
    chk(dg.sealed == 1u, "diag 应报已 seal");
    chk(dg.rebuild_epoch == 1234u, "R8：diag 应原样带出调用方给的代次");
    chk(dg.note_extent_count == 1u, "记账次数应恰为 1（失败的那些不算）");
    chk(dg.bad_marked_clusters == 4u, "判据命中的 4 簇必须在 seal 时标为已用（不看判据必红）");
    chk(g_bad.calls >= 2u, "seal 必须真的问过坏道判据（先只看不动、再标记）");
    chk(ta_count_used() == 14u, "独立重数的已用应为 10(记账) + 4(坏簇)");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK && used == 14u,
        "space 报的已用应与独立重数一致（R6 守恒）");
    chk(stfs_blk_alloc_states(TA_CTX, TA_FIRST + 20u, 4u, st) == STFS_BLK_OK &&
        st[0] == STFS_CLUSTER_USED && st[3] == STFS_CLUSTER_USED,
        "坏簇在 states 里必须报已用（永不可发出）");
    chk(stfs_blk_alloc_states(TA_CTX, TA_FIRST + 24u, 1u, st) == STFS_BLK_OK &&
        st[0] == STFS_CLUSTER_FREE, "坏簇之外仍应空闲（不得整卷误标）");

    /* 分配：顺序优先 + next-fit + 跳过已用/坏簇 */
    chk(stfs_blk_alloc_reserve(TA_CTX, 8u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_OK && at == (uint64_t)TA_FIRST + 10u,
        "首个连续 8 簇应落在记账段之后的第一个空隙（顺序优先）");
    chk(stfs_blk_alloc_reserve(TA_CTX, 4u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_OK && at == (uint64_t)TA_FIRST + 24u,
        "next-fit 应落到坏簇段之后的第一个连续 4 簇");
    chk(ta_count_used() == 26u, "两笔发出后已用应为 14 + 8 + 4（守恒）");

    /* 归还：只认"本会话发出"；重复 / 非本会话 / 越界都必须报错 */
    chk(stfs_blk_alloc_release(TA_CTX, TA_FIRST + 10u, 8u) == STFS_BLK_OK, "归还应成功");
    chk(stfs_blk_alloc_release(TA_CTX, TA_FIRST + 10u, 8u) == STFS_BLK_ERR_NOT_HELD,
        "重复释放必须 NOT_HELD（静默成功 ⇒ 计数漂移 ⇒ 必红）");
    chk(stfs_blk_alloc_release(TA_CTX, TA_FIRST + 20u, 4u) == STFS_BLK_ERR_NOT_HELD,
        "重建/坏簇登记的已用区不得被 release（回收走 hold/unhold 授权通道）");
    chk(stfs_blk_alloc_release(TA_CTX, TA_FIRST + 200u, 1u) == STFS_BLK_ERR_RANGE,
        "越界释放应 RANGE");
    chk(stfs_blk_alloc_states(TA_CTX, TA_FIRST + 10u, 8u, st) == STFS_BLK_OK &&
        st[0] == STFS_CLUSTER_FREE, "归还之后该段必须回到空闲（可被复用）");
    chk(stfs_blk_alloc_reserve(TA_CTX, 0u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_ERR_BADARG, "请求 0 簇应 BADARG（不是什么都不做）");
    chk(stfs_blk_alloc_reserve(TA_CTX, (uint64_t)TA_TOTAL + 1u,
                               STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) == STFS_BLK_ERR_NO_FREE,
        "超过容量应如实 NO_FREE（不是越额）");
    chk(stfs_blk_alloc_reserve(TA_CTX, 1u, STFS_BLK_ALLOC_PURPOSE_RECLAIM, &at) ==
        STFS_BLK_ERR_BADARG, "RECLAIM 不是分配用途：应 BADARG");
    chk(stfs_blk_alloc_reserve(TA_CTX, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, NULL) ==
        STFS_BLK_ERR_BADARG, "空输出指针应 BADARG");

    /* 紧急保留：NORMAL 不得越过 5% 保留线（60/64），EMERGENCY 显式借用 */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "紧急保留用例重新 init 应成功");
    g_bad.count = 0u;
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "空卷 seal 应成功");
    chk(stfs_blk_alloc_reserve(TA_CTX, 60u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_OK, "恰好用满 95%（60/64）应允许（边界含）");
    chk(stfs_blk_alloc_reserve(TA_CTX, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_ERR_NO_FREE, "越过保留线：常规写入一律 NO_SPACE（以 NO_FREE 表达）");
    chk(stfs_blk_alloc_diag(TA_CTX, &dg) == STFS_BLK_OK && dg.reserve_fail_no_space >= 1u,
        "如实放不下必须记账（诊断可见）");
    chk(stfs_blk_alloc_reserve(TA_CTX, 1u, STFS_BLK_ALLOC_PURPOSE_EMERGENCY, &at) ==
        STFS_BLK_OK, "EMERGENCY 显式借用紧急保留应成功（用途与 30 层同步）");

    /* R2：运行期"变坏"的候选必须不发且记账 */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "坏道用例重新 init 应成功");
    g_bad.first = 0u;
    g_bad.count = 0u;
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "全好卷 seal 应成功");
    g_bad.first = TA_FIRST + 2u;
    g_bad.count = 1u;                  /* seal 之后 102 号簇"变坏" */
    chk(stfs_blk_alloc_reserve(TA_CTX, 8u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_ERR_NO_FREE,
        "候选含坏簇必须不发（忽略运行期判据 ⇒ 会返回簇号 ⇒ 必红）");
    chk(stfs_blk_alloc_diag(TA_CTX, &dg) == STFS_BLK_OK && dg.bad_skip_clusters >= 8u,
        "被坏道跳过的簇数必须记账（跳过也要可见）");

    /* R2 的"查不到"两端：未授权必须失败且一字不改；显式授权后可用但降级可见 */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "未知判据用例重新 init 应成功");
    g_bad.count = 0u;
    g_bad.unknown = 1u;
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_ERR_BAD_CLUSTER,
        "判据查不到且未授权降级 ⇒ seal 必须 BAD_CLUSTER（把未知当好 ⇒ 必红）");
    chk(stfs_blk_alloc_diag(TA_CTX, &dg) == STFS_BLK_OK && dg.sealed == 0u &&
        dg.used_clusters == 0u, "失败必须一字不改（sealed 仍 0、已用仍 0）");
    chk(stfs_blk_alloc_reserve(TA_CTX, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_ERR_NOT_READY, "seal 失败后仍不得发簇（R7）");
    chk(ta_init(STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD, 1u) == (int)STFS_BLK_OK,
        "显式授权降级后重新 init 应成功");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK,
        "显式授权（人工确认）后 seal 应成功（放宽必须显式授权）");
    chk(stfs_blk_alloc_diag(TA_CTX, &dg) == STFS_BLK_OK && dg.degraded_no_bad == 1u &&
        dg.bad_unknown_clusters >= 1u,
        "降级必须可见（degraded_no_bad / bad_unknown_clusters 都要有数）");
    chk(stfs_blk_alloc_reserve(TA_CTX, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_OK && at == (uint64_t)TA_FIRST,
        "授权降级下 reserve 应照常发出（但降级有痕）");

    /* 未授权时 reserve 遇未知：如实报"判据不可用"，不冒充"放不下" */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "未授权未知用例重新 init 应成功");
    g_bad.unknown = 1u;
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_ERR_BAD_CLUSTER, "seal 遇未知必须失败（未授权）");
    g_bad.unknown = 0u;
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "判据恢复后 seal 应成功");
    g_bad.unknown = 1u;
    chk(stfs_blk_alloc_reserve(TA_CTX, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_ERR_BAD_CLUSTER,
        "reserve 遇未知判据必须如实报判据不可用（不是冒充放不下）");
    chk(stfs_blk_alloc_diag(TA_CTX, &dg) == STFS_BLK_OK && dg.reject_unknown_bad >= 1u,
        "因未知被拒发必须记账");

    /* 幽灵上下文：指向未 init / 被覆写的内存 ⇒ 一律明确报错 */
    g_bad.unknown = 0u;
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "幽灵上下文用例重新 init 应成功");
    g_ctx_words[0] = 0u;               /* 覆写魔数（模拟未初始化 / 指针错位） */
    chk(stfs_blk_alloc_states(TA_CTX, TA_FIRST, 1u, st) == STFS_BLK_ERR_BADARG,
        "被覆写的上下文应 BADARG（魔数是判据，不是装饰）");
    chk(stfs_blk_alloc_reserve(TA_CTX, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_ERR_BADARG, "被覆写的上下文 reserve 应 BADARG");
    chk(stfs_blk_alloc_diag(TA_CTX, &dg) == STFS_BLK_ERR_BADARG, "被覆写的上下文 diag 应 BADARG");

    /* 重建幂等：重新 init 不得继承上一代的占用 */
    chk(ta_init(0u, 0u) == (int)STFS_BLK_OK, "幂等用例重新 init 应成功");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST, 32u) == STFS_BLK_OK, "记账 32 簇应成功");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK && used == 32u,
        "记账后已用应为 32");
    chk(ta_init(0u, 0u) == (int)STFS_BLK_OK, "再次 init 应成功");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK && used == 0u,
        "重新 init 必须清掉上一代的占用（不继承幽灵占用）");
    chk(stfs_blk_alloc_states(TA_CTX, TA_FIRST, TA_TOTAL, st) == STFS_BLK_OK &&
        st[0] == STFS_CLUSTER_FREE && st[TA_TOTAL - 1u] == STFS_CLUSTER_FREE,
        "重新 init 后全卷应回到空闲");

    ta_verdict("AC-70.15", before);
    return (int)(g_fails - before);
}

/* ══════════════════════════════════════════════════════════════════
 * AC-70.16 保留语义：hold 报已用且不发出、unhold 撤销、回收授权通道（§8.2/§8.3）
 * ══════════════════════════════════════════════════════════════════ */
static int test_ac70_16(void)
{
    stfs_blk_alloc_diag_t dg;
    stfs_cluster_state_t st[TA_TOTAL];
    uint64_t used = 0u;
    uint64_t total = 0u;
    uint64_t at = 0u;
    unsigned before = g_fails;

    /* ── 保留区：states 报已用 + reserve 跳过（两处都要有） ───────────── */
    ta_zero(&g_bad, (uint32_t)sizeof(g_bad));
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "保留用例 init 应成功");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "空卷 seal 应成功");
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST, 8u, STFS_BLK_ALLOC_PURPOSE_RECLAIM) ==
        STFS_BLK_OK, "对空闲区间 hold 应成功");
    chk(stfs_blk_alloc_states(TA_CTX, TA_FIRST, 8u, st) == STFS_BLK_OK &&
        st[0] == STFS_CLUSTER_USED && st[7] == STFS_CLUSTER_USED,
        "保留区在 states 里必须报已用（报空闲 ⇒ R1 破 ⇒ 必红）");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK && used == 8u,
        "保留区必须计入已用（8/64）");
    chk(stfs_blk_alloc_diag(TA_CTX, &dg) == STFS_BLK_OK && dg.held_clusters == 8u &&
        dg.last_hold_purpose == STFS_BLK_ALLOC_PURPOSE_RECLAIM,
        "diag 应报保留簇数与最近用途");
    chk(stfs_blk_alloc_reserve(TA_CTX, 8u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_OK && at == (uint64_t)TA_FIRST + 8u,
        "reserve 必须跳过保留区（发到保留区 ⇒ 必红）");
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST + 4u, 2u, STFS_BLK_ALLOC_PURPOSE_RECLAIM) ==
        STFS_BLK_ERR_OVERLAP, "与已持有区间重叠必须 OVERLAP");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK && used == 16u,
        "OVERLAP 之后计数不得变化（16 = 8 保留 + 8 发出）");
    chk(stfs_blk_alloc_release(TA_CTX, TA_FIRST, 8u) == STFS_BLK_ERR_NOT_HELD,
        "保留区不得被 release（必须先 unhold）");
    chk(stfs_blk_alloc_states(TA_CTX, TA_FIRST, 1u, st) == STFS_BLK_OK &&
        st[0] == STFS_CLUSTER_USED, "release 被拒之后保留区仍必须报已用");
    chk(stfs_blk_alloc_unhold(TA_CTX, TA_FIRST + 8u, 4u) == STFS_BLK_ERR_NOT_HELD,
        "unhold 非保留区（已发出区）必须 NOT_HELD");
    chk(stfs_blk_alloc_unhold(TA_CTX, TA_FIRST, 8u) == STFS_BLK_OK, "unhold 保留区应成功");
    chk(stfs_blk_alloc_states(TA_CTX, TA_FIRST, 8u, st) == STFS_BLK_OK &&
        st[0] == STFS_CLUSTER_FREE, "unhold 之后该段必须回到空闲");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK && used == 8u,
        "unhold 后已用应只剩发出的 8 簇");
    chk(stfs_blk_alloc_release(TA_CTX, TA_FIRST, 8u) == STFS_BLK_ERR_NOT_HELD,
        "unhold 之后这段是空闲：release 必须 NOT_HELD（不静默成功）");
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST, 8u, 7u) == STFS_BLK_ERR_BADARG,
        "非法用途应 BADARG（用途不许猜）");
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST + 200u, 1u, STFS_BLK_ALLOC_PURPOSE_RECLAIM) ==
        STFS_BLK_ERR_RANGE, "越界 hold 应 RANGE");

    /* ── 回收授权通道（§8.3）：重建(已用) → hold(RECLAIM) → unhold ───── */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "回收通道用例 init 应成功");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST, 16u) == STFS_BLK_OK,
        "把一段盘上真相登记为已用");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "seal 应成功");
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST, 16u, STFS_BLK_ALLOC_PURPOSE_RECLAIM) ==
        STFS_BLK_OK, "对重建登记的已用区 hold 应成功（回收授权通道）");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK && used == 16u,
        "已用区转保留不得重复计数（重复计数 ⇒ 必红）");
    chk(stfs_blk_alloc_diag(TA_CTX, &dg) == STFS_BLK_OK && dg.held_clusters == 16u,
        "diag 应报保留 16 簇");
    chk(stfs_blk_alloc_reserve(TA_CTX, 4u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_OK && at == (uint64_t)TA_FIRST + 16u,
        "保留的已用区同样不得被发出（发到保留区 ⇒ 必红）");
    chk(stfs_blk_alloc_unhold(TA_CTX, TA_FIRST, 16u) == STFS_BLK_OK,
        "unhold 应成功：区间收归分配器所有（回收的落点）");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK && used == 4u,
        "回收后已用应只剩那 4 簇");
    chk(stfs_blk_alloc_states(TA_CTX, TA_FIRST, 16u, st) == STFS_BLK_OK &&
        st[0] == STFS_CLUSTER_FREE && st[15] == STFS_CLUSTER_FREE,
        "回收后该段必须空闲（可复用）");
    chk(stfs_blk_alloc_reserve(TA_CTX, 16u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_OK && at == (uint64_t)TA_FIRST,
        "回收出的区间必须能被重新发出（否则回收没意义）");

    /* ── §8.2 候选③：HOLD_ONLY_WHEN_VIRGIN（默认关；打开后如实 STATE） ── */
    chk(ta_init(STFS_BLK_ALLOC_FLAG_HOLD_ONLY_WHEN_VIRGIN, 1u) == (int)STFS_BLK_OK,
        "候选③用例 init 应成功");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "seal 应成功");
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST, 4u, STFS_BLK_ALLOC_PURPOSE_RECLAIM) ==
        STFS_BLK_OK, "本会话还没有发出过簇 + 区间全空闲 ⇒ 允许 hold");
    chk(stfs_blk_alloc_unhold(TA_CTX, TA_FIRST, 4u) == STFS_BLK_OK, "unhold 应成功");
    chk(stfs_blk_alloc_reserve(TA_CTX, 4u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) ==
        STFS_BLK_OK, "本会话已发出过簇（reserved_total != 0）");
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST + 40u, 4u, STFS_BLK_ALLOC_PURPOSE_RECLAIM) ==
        STFS_BLK_ERR_STATE,
        "候选③下已分配过就不许再 hold 复用 ⇒ 如实 STATE（静默复用 ⇒ 必红）");
    chk(stfs_blk_alloc_space(TA_CTX, &used, &total) == STFS_BLK_OK && used == 4u,
        "STATE 之后计数不得变化（不部分生效）");

    chk(ta_init(STFS_BLK_ALLOC_FLAG_HOLD_ONLY_WHEN_VIRGIN, 1u) == (int)STFS_BLK_OK,
        "候选③第二用例 init 应成功");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST, 4u) == STFS_BLK_OK, "登记 4 簇已用");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "seal 应成功");
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST, 4u, STFS_BLK_ALLOC_PURPOSE_RECLAIM) ==
        STFS_BLK_ERR_STATE,
        "候选③只允许此前完全空闲的区间：重建登记的已用区 ⇒ STATE（不静默复用）");

    ta_verdict("AC-70.16", before);
    return (int)(g_fails - before);
}

/* ══════════════════════════════════════════════════════════════════
 * B10/J2："没冷透的簇在 reserve 时不被发出"（判据 J2）
 *
 * 补的缺口：冷却判词原本只落在**调用方状态表**上（DELAYED），分配器码表没有 DELAYED，
 * 于是 reserve 会把仍在冷却的簇当空闲发出去 —— 唯一护栏是调用方自己记得再 hold 一次。
 *
 * 牙（每条都能红）：
 *   ① 未接线 ⇒ cooling_diag 必须报 probe_set == 0（"没接冷却表"不许被藏起来）；
 *   ② 未 seal 就接线 ⇒ NOT_READY（R7：重建期不许假装判过冷却）；
 *   ③ **冷却区间必须发不出去**：reserve 拿到的首簇必须落在冷却区之外，且 skips > 0
 *      （实现缺失 ⇒ 直接拿到冷却区首簇 ⇒ 必红）；
 *   ④ 负对照：**注销判据后**同一段能被发出（证明 ③ 的不发确实是冷却判据干的，不是偶然）；
 *   ⑤ 判据答"查不到" ⇒ fail-closed：整卷发不出（NO_FREE）且 unknown_rejects > 0，
 *      且**不得**冒充坏簇（返回值不许是 BAD_CLUSTER）。
 * ══════════════════════════════════════════════════════════════════ */
typedef struct ta_cool_cfg {
    uint64_t first;    /* 冷却区间（绝对簇号）起点 */
    uint64_t count;    /* 0 = 无冷却区间 */
    uint8_t  unknown;  /* 1 = 判据一律回"查不到" */
    uint64_t calls;    /* 被问了几次（判据必须真的被问过） */
} ta_cool_cfg_t;

static ta_cool_cfg_t g_cool;

static uint8_t ta_cool_fn(void *cookie, uint64_t cluster, uint8_t *out_cooling)
{
    (void)cookie;
    g_cool.calls += 1u;
    if (out_cooling == NULL) {
        return 0u;
    }
    *out_cooling = 0u;
    if (g_cool.unknown != 0u) {
        return 0u;                      /* 查不到：调用方不得当成"不冷却" */
    }
    if (g_cool.count != 0u) {
        if (cluster >= g_cool.first && cluster < g_cool.first + g_cool.count) {
            *out_cooling = 1u;
        }
    }
    return 1u;
}

static int test_j2_cooling(void)
{
    uint8_t  probe_set = 0x5Au;
    uint64_t skips = 0u;
    uint64_t unknown_rejects = 0u;
    uint64_t at = 0u;
    unsigned before = g_fails;
    stfs_blk_status_t rc;

    /* ① 未接线：reserve 行为与旧版一致，且"没接冷却表"必须看得见。 */
    g_bad.calls = 0u;
    g_bad.count = 0u;
    g_bad.unknown = 0u;
    ta_zero(&g_cool, (uint32_t)sizeof(g_cool));
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "J2 init 应成功（坏道判据在、但无坏簇；无冷却判据）");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "J2 seal 应成功");
    chk(stfs_blk_alloc_cooling_diag(TA_CTX, &probe_set, &skips, &unknown_rejects) ==
            STFS_BLK_OK && probe_set == 0u,
        "未接线 ⇒ probe_set == 0（没接冷却表必须可见，不许假装判过）");

    /* ② 未 seal 就接线 ⇒ NOT_READY（R7）。 */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "J2 重新 init 应成功");
    chk(stfs_blk_alloc_set_cooling_probe(TA_CTX, ta_cool_fn, &g_cool) ==
            STFS_BLK_ERR_NOT_READY,
        "负对照：未 seal 就接线 ⇒ NOT_READY（重建期不许假装判过冷却）");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "J2 seal 应成功");
    chk(stfs_blk_alloc_set_cooling_probe(TA_CTX, ta_cool_fn, &g_cool) == STFS_BLK_OK,
        "seal 后接线应成功");
    probe_set = 0u;
    chk(stfs_blk_alloc_cooling_diag(TA_CTX, &probe_set, &skips, &unknown_rejects) ==
            STFS_BLK_OK && probe_set == 1u,
        "接线后 ⇒ probe_set == 1");

    /* ③ 冷却区间 [TA_FIRST, TA_FIRST+8) 必须发不出去。 */
    g_cool.first = (uint64_t)TA_FIRST;
    g_cool.count = 8u;
    g_cool.unknown = 0u;
    g_cool.calls = 0u;
    at = 0u;
    rc = stfs_blk_alloc_reserve(TA_CTX, 4u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at);
    chk(rc == STFS_BLK_OK, "J2 冷却区之外仍应能分配（不是整卷不可用）");
    chk(g_cool.calls > 0u, "冷却判据必须真的被问过（判据没被调 ⇒ 等于没接线）");
    chk(at >= (uint64_t)TA_FIRST + 8u,
        "J2 正题：没冷透的簇在 reserve 时不被发出（拿到冷却区首簇 ⇒ 必红）");
    skips = 0u;
    unknown_rejects = 0u;
    chk(stfs_blk_alloc_cooling_diag(TA_CTX, NULL, &skips, &unknown_rejects) == STFS_BLK_OK &&
        skips > 0u,
        "因冷却被跳过的簇数必须记账（跳过不可静默）");
    /*
     * 人类 2026-11-11 追加判据：**"只前进一簇"必须与"整段放弃"在观测面上分得开**。
     *
     * 冷却区 [TA_FIRST, TA_FIRST+8) 正好是空闲段的**头部**、后面还有 56 簇干净空间：
     *   · 只前进一簇 ⇒ 逐簇越过 8 个冷却簇 ⇒ skips **恰好 == 8**，且能从 TA_FIRST+8 发出；
     *   · 整段放弃   ⇒ 要么 skips 记成整段长度（64），要么 reserve 直接 NO_FREE。
     * 所以 `skips == 8` 这条等式就是这两种实现的分界线（写成 `> 0` 分不开）。
     */
    chk(skips == 8u,
        "只前进一簇的观测面：连续 8 个冷却簇 ⇒ skips 恰为 8（整段放弃会记成整段长度）");

    /* ④ 负对照：注销判据后，同一段冷却区能被发出 ⇒ ③ 的不发是判据干的。 */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "J2 负对照重新 init 应成功");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "J2 负对照 seal 应成功");
    chk(stfs_blk_alloc_set_cooling_probe(TA_CTX, NULL, NULL) == STFS_BLK_OK,
        "注销冷却判据应成功（NULL = 退回旧行为）");
    at = 0u;
    chk(stfs_blk_alloc_reserve(TA_CTX, 4u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) == STFS_BLK_OK &&
        at == (uint64_t)TA_FIRST,
        "负对照：注销判据后同一段可被发出（证明 ③ 的不发确实是冷却判据干的）");

    /* ⑤ 判据"查不到" ⇒ fail-closed，且不得冒充坏簇。 */
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "J2 查不到用例 init 应成功");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "J2 查不到用例 seal 应成功");
    g_cool.unknown = 1u;
    g_cool.count = 0u;
    chk(stfs_blk_alloc_set_cooling_probe(TA_CTX, ta_cool_fn, &g_cool) == STFS_BLK_OK,
        "J2 查不到用例接线应成功");
    at = 0u;
    rc = stfs_blk_alloc_reserve(TA_CTX, 4u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at);
    chk(rc == STFS_BLK_ERR_NO_FREE,
        "判据查不到 ⇒ fail-closed：整卷发不出（未知不得当成不冷却）");
    chk(rc != STFS_BLK_ERR_BAD_CLUSTER,
        "冷却的查不到不许冒充坏簇（两个事实两个码）");
    unknown_rejects = 0u;
    chk(stfs_blk_alloc_cooling_diag(TA_CTX, NULL, NULL, &unknown_rejects) == STFS_BLK_OK &&
        unknown_rejects > 0u,
        "因冷却判据查不到被拒发的次数必须记账");

    ta_verdict("J2", before);
    return (int)(g_fails - before);
}

/* ══════════════════════════════════════════════════════════════════
 * 跨权威守恒断言（Lead 2026-11-13 裁定 ②）：**任何时刻**
 *
 *     Σ(位图 USED+RESERVED+HELD 簇数) == used_total
 *
 * 为什么它比任何单点检查都灵：`used_total` 是**计数**，位图是**状态**；
 * 两者不一致的**那一刻**就有 errno 级证据（差几簇、在哪一簇），
 * 不必等到某个分配碰巧失败（本包那次实测就是「前 32 轮好、第 33 轮 NO_SPACE」——
 * 计数一旦漂移，最终一定以「空间还在却报放不下」的形式炸出来）。
 *
 * 口径：**不新增查询 API**（用既有的 `stfs_blk_alloc_states` 逐簇重数 + `diag.used_clusters`）。
 * 牙：`ta_conservation_holds(delta)` 的 `delta = -1` 必须报「不相等」——
 * 也就是「手工把 used_total 减 1 ⇒ 必红」这条变异。
 * ══════════════════════════════════════════════════════════════════ */
static int ta_conservation_holds(int delta);
static void ta_check_conservation(const char *where);

/* ── 守恒断言的实现 ───────────────────────────────────────────────── */
static int ta_conservation_holds(int delta)
{
    stfs_blk_alloc_diag_t dg;
    uint64_t bmp;

    ta_zero(&dg, (uint32_t)sizeof(dg));
    dg.struct_size = (uint32_t)sizeof(dg);
    if (stfs_blk_alloc_diag(TA_CTX, &dg) != STFS_BLK_OK) {
        return 0;
    }
    bmp = ta_count_used();
    if (bmp == (uint64_t)-1) {
        return 0;
    }
    /* delta 是**注入的漂移**：0 = 真判据；-1 = 变异（模拟 used_total 少 1） */
    if ((int64_t)bmp + (int64_t)delta != (int64_t)dg.used_clusters) {
        printf("  [conservation] 位图 %llu + 漂移 %d != used_total %llu\n",
               (unsigned long long)bmp, delta, (unsigned long long)dg.used_clusters);
        return 0;
    }
    return 1;
}

static void ta_check_conservation(const char *where)
{
    chk(ta_conservation_holds(0), where);
}

/* ══════════════════════════════════════════════════════════════════
 * 守恒用例：每个状态过渡之后都对一次账；最后一条是**变异**（必须红）。
 * ══════════════════════════════════════════════════════════════════ */
static int test_conservation(void)
{
    uint64_t at = 0u;
    unsigned before = g_fails;

    ta_zero(&g_bad, (uint32_t)sizeof(g_bad));
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "守恒：init");
    ta_check_conservation("守恒①：init 之后（全空闲，used_total == 0）");

    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST, 16u) == STFS_BLK_OK, "守恒：note 16 簇");
    ta_check_conservation("守恒②：note_extent 之后（位图 USED 与计数同步 +16）");

    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "守恒：seal");
    ta_check_conservation("守恒③：seal 之后（坏道扫描可能改状态 ⇒ 必须仍相等）");

    chk(stfs_blk_alloc_reserve(TA_CTX, 8u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL, &at)
        == STFS_BLK_OK, "守恒：reserve 8 簇");
    ta_check_conservation("守恒④：reserve 之后（RESERVED 计入 used_total）");

    chk(stfs_blk_alloc_release(TA_CTX, at, 8u) == STFS_BLK_OK, "守恒：release 8 簇");
    ta_check_conservation("守恒⑤：release 之后（回到 FREE 且计数同步 −8）");

    /* 重建(已用) → hold(RECLAIM) → unhold：这是 05 释放「非本会话区间」的真实路径 */
    chk(stfs_blk_alloc_hold(TA_CTX, TA_FIRST, 4u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_RECLAIM)
        == STFS_BLK_OK, "守恒：hold(RECLAIM) 重建区间");
    ta_check_conservation("守恒⑥：hold 之后（本就是 USED ⇒ 计数不得重复加）");

    chk(stfs_blk_alloc_unhold(TA_CTX, TA_FIRST, 4u) == STFS_BLK_OK, "守恒：unhold");
    ta_check_conservation("守恒⑦：unhold 之后（4 簇真的回 FREE，计数同步 −4）");

    /* ★ 变异：手工把 used_total 当少 1 —— 断言必须报不相等（否则这条判据是恒真式） */
    chk(ta_conservation_holds(-1) == 0,
        "守恒⑧（变异）：used_total 少 1 ⇒ 断言必须红（判据不是恒真式）");
    chk(ta_conservation_holds(0) == 1, "守恒⑨：漂移归 0 之后必须重新相等");

    ta_verdict("CONS", before);
    return (int)(g_fails - before);
}

/* ══════════════════════════════════════════════════════════════════
 * 放置偏好（`place_hint` 的分配器落点）：`stfs_blk_alloc_reserve_place()`
 *
 * 判据分四层，每层都配会红的负对照：
 *   ① **采纳证据**：同一初态下"带偏好"的落点距离**显著小于**对照组（next-fit）；
 *      对照组不是编出来的：它就是同一几何下不带偏好的那一次分配。
 *   ② **未采纳可区分**：距离超限 / 参照越界 ⇒ `adopted == 0` + 分类 `why`，
 *      而且**照样发得出去**（不许把"建议没满足"报成分配失败）。
 *   ③ **默认行为不改**：`pref == NULL` / `set == 0` 与旧面**逐项相同**
 *      （簇号 + 返回码 + 三个计数器）。
 *   ④ **状态迁移同源**：采纳后的码表与 `used_total` 与旧路径同一套（守恒断言）。
 * ══════════════════════════════════════════════════════════════════ */

/* 放置用例的几何（绝对簇号，全部由调用方给）：
 *   已用：idx 0（参照对象自己的首簇）/ idx 1 / idx 6..15
 *   空闲：idx 2..5（**近段**，4 簇；离参照簇 2）与 idx 16..63（**远段**，48 簇；离参照簇 16） */
static void tp_geom(void)
{
    ta_zero(&g_bad, (uint32_t)sizeof(g_bad));
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "PLACE：init");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST + 0u, 1u) == STFS_BLK_OK, "PLACE：note 参照簇");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST + 1u, 1u) == STFS_BLK_OK, "PLACE：note 间隔簇");
    chk(stfs_blk_alloc_note_extent(TA_CTX, TA_FIRST + 6u, 10u) == STFS_BLK_OK, "PLACE：note 分隔带");
    chk(stfs_blk_alloc_seal(TA_CTX) == STFS_BLK_OK, "PLACE：seal");
}

/** 把 cursor 挪到**远端**（近段只有 4 簇 ⇒ 8 簇的 next-fit 必落 16..23 ⇒ cursor = 24）。 */
static void tp_push_cursor_far(void)
{
    uint64_t at = 0u;

    chk(stfs_blk_alloc_reserve(TA_CTX, 8u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL, &at)
            == STFS_BLK_OK && at == TA_FIRST + 16u,
        "PLACE：预热把 cursor 推到远端（next-fit 落 16..23）");
}

/** 相对环距离的**测试侧独立算法**（不调实现里的同名逻辑：距离判据不能自己证明自己）。 */
static uint64_t g_tp_last_first;   /* 最近一次 tp_case 真的发出的首簇（距离由它算，不由期望值算） */

static uint64_t tp_dist(uint64_t first_abs, uint64_t near_abs)
{
    uint64_t a = first_abs - (uint64_t)TA_FIRST;
    uint64_t b = near_abs - (uint64_t)TA_FIRST;
    uint64_t d = (a >= b) ? (a - b) : (b - a);

    return (d <= (uint64_t)TA_TOTAL / 2u) ? d : ((uint64_t)TA_TOTAL - d);
}

/** 一次"发 4 簇"的对照/带偏好实验。返回 0 = 本组检查全过。 */
static int tp_case(uint8_t use_pref, uint64_t max_distance, uint64_t near_abs,
                   stfs_blk_status_t want_rc, uint64_t want_first,
                   uint32_t want_adopted, uint32_t want_why,
                   const char *label, uint64_t *out_distance)
{
    stfs_blk_place_pref_t p;
    stfs_blk_place_result_t r;
    stfs_blk_status_t rc;
    uint64_t at = 0u;
    unsigned before = g_fails;

    tp_geom();
    tp_push_cursor_far();
    ta_zero(&p, (uint32_t)sizeof(p));
    ta_zero(&r, (uint32_t)sizeof(r));
    p.near_cluster = near_abs;
    p.max_distance = max_distance;
    p.set = (uint32_t)use_pref;
    rc = stfs_blk_alloc_reserve_place(TA_CTX, 4u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL,
                                      (use_pref != 0u) ? &p : NULL, &r, &at);
    printf("   %-22s rc=%d first=%llu adopted=%u why=%u distance=%llu\n", label, (int)rc,
           (unsigned long long)at, (unsigned)r.adopted, (unsigned)r.why,
           (unsigned long long)r.distance);
    chk(rc == want_rc, label);
    chk(at == want_first, label);
    chk(r.adopted == want_adopted, label);
    chk(r.why == want_why, label);
    chk(r.first_cluster == at, label);
    g_tp_last_first = at;
    if (out_distance != NULL) {
        *out_distance = r.distance;
    }
    /* 采纳后码表真的是 RESERVED（不是"报采纳、其实没发"） */
    {
        stfs_cluster_state_t st[4];
        uint32_t i;
        int all_reserved = 1;

        if (rc == STFS_BLK_OK &&
            stfs_blk_alloc_states(TA_CTX, at, 4u, st) == STFS_BLK_OK) {
            for (i = 0u; i < 4u; i++) {
                if (st[i] != STFS_CLUSTER_USED) {
                    all_reserved = 0;
                }
            }
        } else {
            all_reserved = 0;
        }
        chk(all_reserved, label);
    }
    return (int)(g_fails - before);
}

/** 同一初态两跑：旧面 vs 带 pref 面（pref NULL / set == 0）——簇号与三计数逐项相同。 */
static int tp_default_unchanged(void)
{
    stfs_blk_alloc_diag_t dg_old;
    stfs_blk_alloc_diag_t dg_new;
    stfs_blk_place_pref_t p;
    uint64_t at_old = 0u;
    uint64_t at_new = 0u;
    unsigned before = g_fails;

    tp_geom();
    tp_push_cursor_far();
    chk(stfs_blk_alloc_reserve(TA_CTX, 4u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL, &at_old)
        == STFS_BLK_OK, "PLACE③：旧面 reserve");
    ta_zero(&dg_old, (uint32_t)sizeof(dg_old));
    dg_old.struct_size = (uint32_t)sizeof(dg_old);
    chk(stfs_blk_alloc_diag(TA_CTX, &dg_old) == STFS_BLK_OK, "PLACE③：旧面读数");

    tp_geom();
    tp_push_cursor_far();
    ta_zero(&p, (uint32_t)sizeof(p));
    p.near_cluster = (uint64_t)0u;
    p.max_distance = 0u;
    p.set = 0u;
    chk(stfs_blk_alloc_reserve_place(TA_CTX, 4u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL,
                                     &p, NULL, &at_new) == STFS_BLK_OK,
        "PLACE③：set==0 走带偏好入口");
    ta_zero(&dg_new, (uint32_t)sizeof(dg_new));
    dg_new.struct_size = (uint32_t)sizeof(dg_new);
    chk(stfs_blk_alloc_diag(TA_CTX, &dg_new) == STFS_BLK_OK, "PLACE③：新面读数");

    chk(at_old == at_new, "PLACE③：簇号逐项相同");
    chk(dg_old.used_clusters == dg_new.used_clusters &&
        dg_old.reserved_total == dg_new.reserved_total &&
        dg_old.bad_skip_clusters == dg_new.bad_skip_clusters &&
        dg_old.reject_unknown_bad == dg_new.reject_unknown_bad,
        "PLACE③：三个计数器逐项相同");
    ta_verdict("PLACE③", before);
    return (int)(g_fails - before);
}

static int test_place_pref(void)
{
    uint64_t d_control = 0u;
    uint64_t d_hint = 0u;
    uint64_t d_over = 0u;
    unsigned before = g_fails;
    stfs_blk_place_pref_t p;
    stfs_blk_place_result_t r;
    uint64_t at = 0u;

    printf("-- 放置偏好（place_hint 的分配器落点）--\n");

    /* ① 对照组：不带偏好 ⇒ next-fit 从 cursor=24 落 24..27（离参照簇 24） */
    chk(tp_case(0u, 0u, (uint64_t)0u, STFS_BLK_OK, TA_FIRST + 24u, 0u,
                STFS_BLK_PLACE_WHY_NO_PREF, "①对照（无偏好）", &d_control) == 0,
        "① 对照组检查全过");
    d_control = tp_dist(g_tp_last_first, TA_FIRST + 0u);

    /* ① 实验组：偏好参照簇 idx 0 ⇒ 最近的 4 簇段是 idx 2..5（距离 2） */
    chk(tp_case(1u, 8u, TA_FIRST + 0u, STFS_BLK_OK, TA_FIRST + 2u, 1u,
                STFS_BLK_PLACE_WHY_NONE, "①带偏好（近段）", &d_hint) == 0,
        "① 带偏好检查全过");
    printf("   → 对照 distance=%llu / 带偏好 distance=%llu（判据：前者显著大于后者）\n",
           (unsigned long long)d_control, (unsigned long long)d_hint);
    /* 对照组没有偏好 ⇒ 结构里的 distance 恒 0（那是 NO_PREF 的定义），
     * 所以它的距离由**实际发出的首簇**独立算（不是拿期望值凑）。 */
    chk(d_hint < d_control && d_control >= 10u * (d_hint + 1u) / 2u,
        "① 采纳证据：带偏好的距离必须显著更小");

    /* ② 未采纳可区分：上界 1 < 最近距离 2 ⇒ 不采纳，但**照样发得出去** */
    chk(tp_case(1u, 1u, TA_FIRST + 0u, STFS_BLK_OK, TA_FIRST + 24u, 0u,
                STFS_BLK_PLACE_WHY_DISTANCE, "②上界不足（距离超限）", &d_over) == 0,
        "② 距离超限检查全过");
    chk(d_over == tp_dist(g_tp_last_first, TA_FIRST + 0u) && d_over == d_control,
        "② 未采纳时落点与对照组逐项相同（建议不改分配结果）");

    /* ② 参照越界 ⇒ 分类 RANGE，不是"采纳了"、也不是"分配失败" */
    chk(tp_case(1u, 8u, (uint64_t)99999u, STFS_BLK_OK, TA_FIRST + 24u, 0u,
                STFS_BLK_PLACE_WHY_RANGE, "②参照越界（RANGE）", NULL) == 0,
        "② 参照越界检查全过");

    /* ② 其它作用域不认识的入参：保留位 / set 超域 ⇒ BADARG（不猜） */
    tp_geom();
    tp_push_cursor_far();
    ta_zero(&p, (uint32_t)sizeof(p));
    p.set = 2u;
    chk(stfs_blk_alloc_reserve_place(TA_CTX, 4u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL,
                                     &p, NULL, &at) == STFS_BLK_ERR_BADARG,
        "② set 超域 ⇒ BADARG");
    p.set = 1u;
    p.reserved0 = 1u;
    chk(stfs_blk_alloc_reserve_place(TA_CTX, 4u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL,
                                     &p, NULL, &at) == STFS_BLK_ERR_BADARG,
        "② 保留位非 0 ⇒ BADARG");

    /* ②' 未 seal ⇒ NOT_READY（R7 的闸门在带偏好入口上同样在） */
    ta_zero(&g_bad, (uint32_t)sizeof(g_bad));
    chk(ta_init(0u, 1u) == (int)STFS_BLK_OK, "②' init（不 seal）");
    ta_zero(&p, (uint32_t)sizeof(p));
    p.set = 1u;
    p.near_cluster = TA_FIRST + 0u;
    chk(stfs_blk_alloc_reserve_place(TA_CTX, 4u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL,
                                     &p, &r, &at) == STFS_BLK_ERR_NOT_READY,
        "②' 未 seal ⇒ NOT_READY（不许发未重建的簇）");

    /* ②'' 放不下 ⇒ 仍如实 NO_FREE（与旧面同码），不是"偏好没满足" */
    tp_geom();
    chk(stfs_blk_alloc_reserve_place(TA_CTX, 60u, (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL,
                                     &p, &r, &at) == STFS_BLK_ERR_NO_FREE,
        "②'' 放不下 ⇒ NO_FREE（与旧面同码）");

    /* ③ 默认行为不改（见 tp_default_unchanged） */
    ta_verdict("PLACE①②", before);
    return (int)(g_fails - before);
}

/* 2026-12-21（GUI 定因）：小请求复用低位归还洞、大请求（数据）frontier 连续：
 *   模拟每笔写 = 大请求 18 簇（>16）+ 小请求 map 1 + 元数据 1；提交后释放上一笔的 map+元数据。
 *   判据：8 笔后数据只分 3 段（D1 / D2 / 其余连续）；旧实现 = 每笔 1 段（8 段）。 */
#define SP_TOTAL 200u
#define SP_LARGE 18u
static uint8_t  sp_scratch[STFS_BLK_ALLOC_SCRATCH_BYTES((uint64_t)SP_TOTAL)];
static uint64_t sp_ctx_words[128];
static int test_small_cursor_policy(void)
{
    stfs_blk_alloc_options_t o;
    stfs_blk_alloc_ctx_t *c = (stfs_blk_alloc_ctx_t *)(void *)sp_ctx_words;
    uint64_t d = 0u, m = 0u, x = 0u, prev_d = 0u;
    uint32_t k, segs = 0u;
    unsigned before = g_fails;

    ta_zero(&g_bad, (uint32_t)sizeof(g_bad));
    ta_zero(sp_scratch, (uint32_t)sizeof(sp_scratch));
    ta_zero(sp_ctx_words, (uint32_t)sizeof(sp_ctx_words));
    ta_zero(&o, (uint32_t)sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.total_clusters = (uint64_t)SP_TOTAL;
    o.flags = STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD | STFS_BLK_ALLOC_FLAG_SMALL_HIGH;
    o.first_cluster = 1000u;
    o.cluster_size = 4096u;
    o.scratch = sp_scratch;
    o.scratch_bytes = (uint32_t)sizeof(sp_scratch);
    chk(stfs_blk_alloc_init(c, &o) == STFS_BLK_OK, "小游标：init");
    chk(stfs_blk_alloc_seal(c) == STFS_BLK_OK, "小游标：seal");
    /* 真实驱动场景：密集写期间旧 map/元数据被 cooling/soft 钉住，不回到分配器（无 release）。
     * 旧策略（小请求自低端 forward）会让小请求紧跟数据 frontier、每轮切一刀；反向高端游标下
     * 8 轮大请求仍应是一整段连续簇。 */
    for (k = 0u; k < 8u; k++) {
        chk(stfs_blk_alloc_reserve(c, SP_LARGE, STFS_BLK_ALLOC_PURPOSE_NORMAL, &d) == STFS_BLK_OK,
            "小游标：大请求（数据）");
        chk(stfs_blk_alloc_reserve(c, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &m) == STFS_BLK_OK,
            "小游标：小请求 map");
        chk(stfs_blk_alloc_reserve(c, 1u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &x) == STFS_BLK_OK,
            "小游标：小请求元数据");
        if (k == 0u) {
            segs = 1u;
        } else if ((uint64_t)d != (uint64_t)prev_d + SP_LARGE) {
            segs += 1u;
        }
        prev_d = d;
    }
    chk(segs == 1u, "小游标：小请求被钉住不归还时，8 笔数据仍连续 1 段（反向高端游标）");
    chk(m > d && x > d, "小游标：小请求落在数据段上方（不切低端 frontier）");
    ta_verdict("SMALL_CURSOR", before);
    return (int)(g_fails - before);
}

/* 2026-12-30：正向 next-fit 不得跨表尾回绕拼段。
 *   TA_TOTAL=8、cursor 推到 6、请求 4：
 *   · 全空闲 ⇒ 必须给出一个连续绝对区间且 at+count <= first+total（不得 6..9 越卷尾）；
 *   · 尾(6,7)+头(0,1) 空闲但中间 2..5 已用 ⇒ 不存在连续 4 簇，必须 NO_FREE（不能拼成一段）。 */
#define TW_TOTAL 8u
#define TW_FIRST 500u
static uint8_t  tw_scratch[STFS_BLK_ALLOC_SCRATCH_BYTES((uint64_t)TW_TOTAL)];
static uint64_t tw_ctx_words[128];

static int test_forward_nextfit_no_wrap(void)
{
    stfs_blk_alloc_options_t o;
    stfs_blk_alloc_ctx_t *c = (stfs_blk_alloc_ctx_t *)(void *)tw_ctx_words;
    stfs_cluster_state_t st[TW_TOTAL];
    uint64_t at = 0u;
    uint32_t i;
    unsigned before = g_fails;

    ta_zero(&g_bad, (uint32_t)sizeof(g_bad));
    ta_zero(tw_scratch, (uint32_t)sizeof(tw_scratch));
    ta_zero(tw_ctx_words, (uint32_t)sizeof(tw_ctx_words));
    ta_zero(&o, (uint32_t)sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.total_clusters = (uint64_t)TW_TOTAL;
    o.first_cluster = (uint64_t)TW_FIRST;
    o.cluster_size = 4096u;
    o.scratch = tw_scratch;
    o.scratch_bytes = (uint32_t)sizeof(tw_scratch);
    o.flags = STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD; /* 正向 next-fit（无坏道判据） */
    chk(stfs_blk_alloc_init(c, &o) == STFS_BLK_OK, "尾回绕：init(8)");
    chk(stfs_blk_alloc_seal(c) == STFS_BLK_OK, "尾回绕：seal(8)");
    c->cursor = 6u;
    chk(stfs_blk_alloc_reserve(c, 4u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) == STFS_BLK_OK,
        "尾回绕：全空闲从 6 请求 4 应成功");
    chk(at >= (uint64_t)TW_FIRST && at + 4u <= (uint64_t)TW_FIRST + (uint64_t)TW_TOTAL,
        "尾回绕：at+count 不越可分配区尾部");
    chk(stfs_blk_alloc_states(c, (uint64_t)TW_FIRST, (uint64_t)TW_TOTAL, st) == STFS_BLK_OK,
        "尾回绕：states 可读");
    for (i = 0u; i < (uint32_t)TW_TOTAL; i++) {
        uint32_t expect = ((uint64_t)(TW_FIRST + i) >= at &&
                           (uint64_t)(TW_FIRST + i) < at + 4u) ? 1u : 0u;
        chk((st[i] == STFS_CLUSTER_FREE) == (expect == 0u),
            "尾回绕：恰好连续 4 簇被发出，无一越表");
    }

    /* 尾+头各自空闲、中段已用：不能把 6,7 与 0,1 拼成一段。 */
    ta_zero(tw_scratch, (uint32_t)sizeof(tw_scratch));
    ta_zero(tw_ctx_words, (uint32_t)sizeof(tw_ctx_words));
    chk(stfs_blk_alloc_init(c, &o) == STFS_BLK_OK, "尾回绕②：init(8)");
    chk(stfs_blk_alloc_note_extent(c, (uint64_t)TW_FIRST + 2u, 4u) == STFS_BLK_OK,
        "尾回绕②：标记中段 2..5 已用");
    chk(stfs_blk_alloc_seal(c) == STFS_BLK_OK, "尾回绕②：seal(8)");
    c->cursor = 6u;
    at = 0u;
    chk(stfs_blk_alloc_reserve(c, 4u, STFS_BLK_ALLOC_PURPOSE_NORMAL, &at) == STFS_BLK_ERR_NO_FREE,
        "尾回绕②：尾+头空闲但无连续 4 簇 ⇒ NO_FREE（不得跨尾拼段）");
    ta_verdict("NEXTFIT_NO_WRAP", before);
    return (int)(g_fails - before);
}

int stfs_run_alloc_state_tests(void)
{
    int fails = 0;
    fails += test_forward_nextfit_no_wrap();
    fails += test_small_cursor_policy();
    fails += test_ac70_15();
    fails += test_ac70_16();
    fails += test_j2_cooling();
    fails += test_conservation();
    fails += tp_default_unchanged();
    fails += test_place_pref();
    return fails;
}


unsigned stfs_alloc_state_checks(void)
{
    return g_checks;
}
