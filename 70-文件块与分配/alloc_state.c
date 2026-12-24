/*
 * alloc_state.c — 包 70（文件块与分配）· 批 70-F
 * **有状态空闲空间分配器**：生命周期（构造 / 重建记账 / 收尾自查）与只读查询。
 *
 * 依据：`决策-有状态分配器.md` §3（接口草案）· §7 R1/R2/R5/R6/R7/R8 · §9.2（失败语义）。
 * 运行期入口（分配 / 归还 / 保留）在 `alloc_run.c`；两文件共用 `alloc_internal.h`。
 *
 * 权属（R1）：本批起"某簇是已分配还是空闲"的**唯一权威在本包**。
 *   - 30 层位图只回答"坏道"（`stfs_st_cluster_is_bad`）；
 *   - 40 层只持有"对象 = 起始簇 + 簇数"，选簇是宿主的（它只声明五个回调）。
 * 代价（§9.3 照录）：状态不落盘 ⇒ 每次挂载要按盘上真相重建一遍（挂载变慢）；
 *   只读挂载可以不重建（与"只读不需要分配"相配）。
 *
 * 纪律：无动态分配、无运行期断言、不含宿主头；几何/容量/簇号一律从入参来。
 */

#include "alloc_internal.h"

/* 构造选项的**加性尺寸下限** = 本层真的读的最后一个字段末端。
 *
 * `stfs_blk_alloc_init` 逐字段读 struct_size / reserved0~3 / total_clusters /
 * first_cluster / cluster_size / scratch / scratch_bytes / flags / rebuild_epoch /
 * is_bad_cluster / bad_cookie（`bad_cookie` 存进上下文，本层**真的读**它）
 * ⇒ 下限到 `bad_cookie` 末端 = 80 = 今天 sizeof。加性只体现"更长照收"这一半。
 * **不许**改回 `!= sizeof`。 */
#define STFS_BLK_ALLOC_OPTS_MIN_BYTES                                           \
    STFS_BLK_OPT_MIN_BYTES(stfs_blk_alloc_options_t, bad_cookie)

uint64_t stfs_blk_alloc_ctx_bytes(const stfs_blk_alloc_options_t *opt)
{
    (void)opt;   /* 目前与选项无关（上下文是定长）；保留参数以便将来分段化不破接口。 */
    return (uint64_t)((sizeof(stfs_blk_alloc_ctx_t) + 7u) & ~(size_t)7u);
}

stfs_blk_status_t stfs_blk_alloc_init(stfs_blk_alloc_ctx_t *ctx,
                                      const stfs_blk_alloc_options_t *opt)
{
    uint64_t need;
    uint64_t i;

    if (ctx == NULL || opt == NULL) {
        return STFS_BLK_ERR_BADARG;
    }
    /* 结构版本必须**至少**覆盖到本层真的读的最后一个字段（`bad_cookie` 末端 = 80，
     * 今天等于 sizeof）：低于下限 ⇒ 拒（不猜字段偏移）；更长 ⇒ 收（尾部不读，
     * 跨编译单元/跨语言的新头照收）。这是 `struct_size` 的加性承诺，不是"大概齐"。 */
    if (opt->struct_size < STFS_BLK_ALLOC_OPTS_MIN_BYTES) {
        return STFS_BLK_ERR_BADARG;
    }
    if (opt->reserved0 != 0u || opt->reserved1 != 0u ||
        opt->reserved2 != 0u || opt->reserved3 != 0u) {
        return STFS_BLK_ERR_BADARG;   /* 保留位必须为 0：不认的位不猜 */
    }
    if ((opt->flags & ~(uint32_t)(STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD |
                                 STFS_BLK_ALLOC_FLAG_HOLD_ONLY_WHEN_VIRGIN |
                                 STFS_BLK_ALLOC_FLAG_SMALL_HIGH |
                                 STFS_BLK_ALLOC_FLAG_BAD_ALL_GOOD)) != 0u) {
        return STFS_BLK_ERR_BADARG;   /* 未知旗标 ⇒ 拒（不假装做到了） */
    }
    /* 几何一律从入参来：0 是非法值，**不猜默认**（与 30 层"不自行发明布局"同一取向）。 */
    if (opt->total_clusters == 0u || opt->cluster_size == 0u) {
        return STFS_BLK_ERR_BADARG;
    }
    /* 区域末端不得回绕（越界即拒，不留"绕回来"的口子）。 */
    if (opt->first_cluster > (~(uint64_t)0) - opt->total_clusters) {
        return STFS_BLK_ERR_BADARG;
    }
    need = STFS_BLK_ALLOC_CODES_BYTES(opt->total_clusters);
    if (need > (uint64_t)0xFFFFFFFFu) {
        return STFS_BLK_ERR_BADARG;   /* 单卷状态表超过 4 GiB：明确报错，不截断。
     * 注意：这是**字节数**界，与簇号位宽无关（B7 宽化未改动此处）。 */
    }
    if (opt->scratch == NULL || (uint64_t)opt->scratch_bytes < need) {
        /* 存储交还调用方：给不够就如实报错，**不自己分配**、也不"少发一部分簇"。 */
        return STFS_BLK_ERR_NO_SCRATCH;
    }

    /* 构造：先清空全部字节（确定性 ⇒ 全部空闲），再落字段。
     * 不依赖调用方把 scratch 清零 —— 否则"上一代的残留"会变成幽灵占用。 */
    for (i = 0u; i < (uint64_t)sizeof(*ctx); i++) {
        ((uint8_t *)ctx)[i] = 0u;
    }
    for (i = 0u; i < need; i++) {
        opt->scratch[i] = 0u;
    }
    ctx->magic = STFS_BLK_ALLOC_MAGIC;
    ctx->sealed = 0u;
    ctx->flags = opt->flags;
    ctx->degraded_no_bad = 0u;
    ctx->first_cluster = opt->first_cluster;
    ctx->total_clusters = opt->total_clusters;
    ctx->cluster_size = opt->cluster_size;
    ctx->rebuild_epoch = opt->rebuild_epoch;
    ctx->codes = opt->scratch;
    ctx->codes_bytes = (uint32_t)need;
    ctx->scratch_bytes = opt->scratch_bytes;
    ctx->is_bad_cluster = opt->is_bad_cluster;
    ctx->bad_cookie = opt->bad_cookie;
    ctx->cursor = 0u;              /* next-fit 自区域首簇起（顺序优先） */
    /* 2026-12-21（GUI5 定因）：小请求反向 next-fit 从区域末端向下扫。
     *   驱动在密集写时把释放的簇 pin 在 cooling/soft 池（不回到分配器），
     *   old small_cursor 从低端随数据 frontier 一起向前跳，每笔都把小元数据塞进数据段之间
     *   ⇒ 映射段 +1/笔，256 笔撞段墙。反向扫让小元数据固定从高端向下，数据自低端连续。 */
    ctx->small_cursor = ((opt->flags & STFS_BLK_ALLOC_FLAG_SMALL_HIGH) != 0u &&
                         opt->total_clusters > 0u)
                            ? (opt->total_clusters - 1u) : 0u;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_blk_alloc_note_extent(stfs_blk_alloc_ctx_t *ctx,
                                             uint64_t first_cluster,
                                             uint64_t cluster_count)
{
    uint64_t base;
    uint64_t i;

    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC) {
        return STFS_BLK_ERR_BADARG;
    }
    if (ctx->sealed != 0u) {
        return STFS_BLK_ERR_STATE;   /* 重建期已收尾：不再接受盘上真相（R7 的边界） */
    }
    if (stfs_blk_range_ok(ctx, first_cluster, cluster_count) == 0u) {
        return STFS_BLK_ERR_RANGE;   /* 越界：不截断、不部分生效 */
    }
    base = first_cluster - ctx->first_cluster;

    /* 预检：与**已有占用**重叠 ⇒ 两个权威 ⇒ 报错，绝不静默合并（§9.2）。 */
    for (i = 0u; i < cluster_count; i++) {
        if (stfs_blk_code_get(ctx, base + i) != STFS_BLK_CODE_FREE) {
            return STFS_BLK_ERR_OVERLAP;
        }
    }
    /* 预检通过才落状态：本函数要么全生效、要么一字不改。 */
    for (i = 0u; i < cluster_count; i++) {
        stfs_blk_code_set(ctx, base + i, STFS_BLK_CODE_USED);
    }
    ctx->used_total += cluster_count;
    ctx->note_extent_count += 1u;
    return STFS_BLK_OK;
}

/**
 * 坏道自查的单趟实现（`apply == 0` 只看不动；`apply != 0` 才标记）。
 *
 * 为什么逐簇问：30 层的权威判据本身逐簇（`stfs_st_cluster_is_bad`）。逐簇问既不浪费
 * （不会因为段里有一个坏簇就否掉整段好簇），也不漏（段中间的坏簇同样问得到）。
 * 为什么两趟：`seal` 的失败语义是"一字不改"（§9.2），而判据可能中途给"查不到"。
 * 先只看不动地走一趟，确认全段可判（或调用方已显式授权降级）之后，第二趟才标记 ——
 * 否则"标记到一半发现查不到"就必须回滚，那会引入第三套中间态。
 * 判据因此必须是**纯查询**（同一轮里每个空闲簇可能被问两次；30 层的坏道位图正是如此）。
 * 返回 0 = 通过；1 = "查不到且未获授权"（调用方报 BAD_CLUSTER，且此刻一字未改）。
 */
static int blk_bad_pass(stfs_blk_alloc_ctx_t *ctx, int apply)
{
    uint64_t i;

    for (i = 0u; i < ctx->total_clusters; i++) {
        uint8_t bad = 0u;
        uint8_t known = 0u;

        if (stfs_blk_code_get(ctx, i) != STFS_BLK_CODE_FREE) {
            continue;                     /* 已用/保留：不在"空闲 ∩ 坏道"的检查面上 */
        }
        if (ctx->is_bad_cluster != NULL) {
            known = ctx->is_bad_cluster(ctx->bad_cookie, ctx->first_cluster + i, &bad);
        }
        if (known == 0u) {
            /* R2：**未提供判据或判据说"查不到"时，不得把"未知"当"好"**。 */
            if ((ctx->flags & STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD) == 0u) {
                return 1;
            }
            if (apply == 0) {
                ctx->degraded_no_bad = 1u;   /* 降级必须**可见**（P4） */
                ctx->bad_unknown_clusters += 1u;
            }
            continue;
        }
        if (bad != 0u && apply != 0) {
            /* 坏簇在 seal 时即标为已用：永不可发出、也不可 release（R2）。
             * 也正因如此，"空闲 ∩ 坏道 == ∅"在 seal 之后**由构造保证**（R6）。 */
            stfs_blk_code_set(ctx, i, STFS_BLK_CODE_USED);
            ctx->used_total += 1u;
            ctx->bad_marked_clusters += 1u;
        }
    }
    return 0;
}

/* b206：word/byte-popcount 重数码表（每簇 2 bit，FREE=0）——语义与逐簇 code_get 计数逐位相同，
 *   只是把 244M 次 2-bit 提取改成 61M 次字节查 4 槽；1TB seal 的两次 recount 从 ~1s 级降到 ~0.1s 级。 */
static uint64_t blk_recount_nonfree(const stfs_blk_alloc_ctx_t *ctx)
{
    const uint8_t *c = ctx->codes;
    uint64_t full = ctx->total_clusters >> 2;
    uint32_t rem = (uint32_t)(ctx->total_clusters & 3ull);
    uint64_t n = 0u;
    uint64_t i;

    for (i = 0u; i < full; i++) {
        uint8_t b = c[i];
        n += (uint64_t)(((b & 0x03u) != 0u) + ((b & 0x0Cu) != 0u) + ((b & 0x30u) != 0u) + ((b & 0xC0u) != 0u));
    }
    if (rem != 0u) {
        uint8_t b = c[full];
        if ((b & 0x03u) != 0u) { n += 1u; }
        if (rem > 1u && (b & 0x0Cu) != 0u) { n += 1u; }
        if (rem > 2u && (b & 0x30u) != 0u) { n += 1u; }
    }
    return n;
}

stfs_blk_status_t stfs_blk_alloc_seal(stfs_blk_alloc_ctx_t *ctx)
{
    uint64_t recount = 0u;

    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC) {
        return STFS_BLK_ERR_BADARG;
    }
    if (ctx->sealed != 0u) {
        return STFS_BLK_ERR_STATE;   /* 重复 seal：不静默成功 */
    }
    /* R6 守恒自查①：**独立重数**一遍码表，与维护的计数逐位对上（计数漂移 = 真缺陷）。 */
    recount = blk_recount_nonfree(ctx);
    if (recount != ctx->used_total || recount > ctx->total_clusters) {
        return STFS_BLK_ERR_STATE;
    }
    /* R6 自查②：空闲 ∩ 坏道 == ∅。先只看不动（失败 ⇒ 一字不改），再标记坏簇。
     * b201 快路：① 调用方用 30 位图权威确认整卷无坏且判据完整（BAD_ALL_GOOD）⇒ 空集，
     * 两趟可跳；② 无判据且已显式 allow_unknown（premark 预开）⇒ 两趟既不会标坏也不会失败
     * （known 恒 0、allow_unknown 已给），跳过只是不再逐簇累加 bad_unknown 计数。 */
    /* b205：b201 的快路本身没问题——b202/b203/b204 的 RO 真因是 `stfs_blk_alloc_init` 的
     * 未知旗标掩码没加 1<<3/1<<4，init 直接 BADARG ⇒ post rebuild 全失败（Alloc* 全空）。
     * b205 把 BAD_ALL_GOOD 加入 init 允许掩码并启用 skip；premark 不再用任何新 flag。 */
    if ((ctx->flags & STFS_BLK_ALLOC_FLAG_BAD_ALL_GOOD) == 0u) {
        if (blk_bad_pass(ctx, 0) != 0) {
            return STFS_BLK_ERR_BAD_CLUSTER;
        }
        if (blk_bad_pass(ctx, 1) != 0) {
            return STFS_BLK_ERR_BAD_CLUSTER;   /* 理论上到不了（第一趟已确认可判） */
        }
    }
    /* 标记之后**再**自查一次守恒（坏簇标记是唯一会加计数的收尾动作）。 */
    recount = blk_recount_nonfree(ctx);
    if (recount != ctx->used_total) {
        return STFS_BLK_ERR_STATE;
    }
    ctx->sealed = 1u;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_blk_alloc_states(const stfs_blk_alloc_ctx_t *ctx,
                                        uint64_t first_cluster,
                                        uint32_t count,
                                        stfs_cluster_state_t *out_states)
{
    uint64_t base;
    uint32_t i;

    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC || out_states == NULL) {
        return STFS_BLK_ERR_BADARG;
    }
    if (stfs_blk_range_ok(ctx, first_cluster, (uint64_t)count) == 0u) {
        return STFS_BLK_ERR_RANGE;
    }
    base = first_cluster - ctx->first_cluster;
    for (i = 0u; i < count; i++) {
        /* 保留区（码 3）在这里**必须报已用** —— 否则 R1 破（§8.2/§9.3 的硬要求）。 */
        out_states[i] = (stfs_blk_code_get(ctx, base + (uint64_t)i) == STFS_BLK_CODE_FREE)
                            ? STFS_CLUSTER_FREE
                            : STFS_CLUSTER_USED;
    }
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_blk_alloc_space(const stfs_blk_alloc_ctx_t *ctx,
                                       uint64_t *out_used_clusters,
                                       uint64_t *out_total_clusters)
{
    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC ||
        out_used_clusters == NULL || out_total_clusters == NULL) {
        return STFS_BLK_ERR_BADARG;
    }
    /* 只报**簇数**：字节换算归宿主（簇大小是宿主给的，本包不替它算）。 */
    *out_used_clusters = ctx->used_total;
    *out_total_clusters = ctx->total_clusters;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_blk_alloc_diag(const stfs_blk_alloc_ctx_t *ctx,
                                      stfs_blk_alloc_diag_t *out)
{
    if (ctx == NULL || ctx->magic != STFS_BLK_ALLOC_MAGIC || out == NULL) {
        return STFS_BLK_ERR_BADARG;
    }
    out->struct_size = (uint32_t)sizeof(stfs_blk_alloc_diag_t);
    out->sealed = ctx->sealed;
    out->rebuild_epoch = ctx->rebuild_epoch;      /* R8：代次可见（原样带出调用方给的） */
    out->note_extent_count = ctx->note_extent_count;
    out->total_clusters = ctx->total_clusters;
    out->used_clusters = ctx->used_total;
    out->free_clusters = ctx->total_clusters - ctx->used_total;
    out->held_clusters = ctx->held_total;
    out->reserved_total = ctx->reserved_total;
    out->released_total = ctx->released_total;
    out->bad_marked_clusters = ctx->bad_marked_clusters;
    out->bad_unknown_clusters = ctx->bad_unknown_clusters;
    out->reject_unknown_bad = ctx->reject_unknown_bad;
    out->bad_skip_clusters = ctx->bad_skip_clusters;
    out->reserve_fail_no_space = ctx->reserve_fail_no_space;
    out->last_hold_purpose = ctx->last_hold_purpose;
    out->degraded_no_bad = ctx->degraded_no_bad;
    out->flags_seen = ctx->flags;
    return STFS_BLK_OK;
}

/* 上下文大小必须是 8 的倍数（本仓跨编译单元的结构对齐约定，与 30 层同一判据）：
 * 隐式尾部填充一旦随编译器变化，跨模块 sizeof 就会漂移。 */
STFS_BLK_LOCK(alloc_ctx_size_multiple_of_8, sizeof(stfs_blk_alloc_ctx_t) % 8u == 0u);
