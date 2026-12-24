/*
 * refcount_store.c — StFS 开发包 40（元数据引擎）：引用计数表的**盘上形态与接线**
 * ============================================================================
 *
 * 三层分工：
 *   · refcount.c       —— 纯数据结构（计数语义 / 事务 / 扩容），不碰盘、不碰 ctx；
 *   · 本文件            —— 盘上形态（根索引 + 分片，见 stfs_meta_layout.h §9）、挂载装载、
 *                          「表坏了/旧卷没有表」时的重建、提交期 stage/fill、边操作；
 *   · cow.c / ledger.c —— 调用点（提交路径的 retain/release、挂载顺序、回收判据）。
 *
 * 为什么表要落盘（方案 B，人类 2026-12-15 裁定 Q1）：计数是"事后可查"的事实（诊断 / repair
 * 不必重走全卷遍历）。代价是它自己也要 CoW、也要有回收纪律——自举口径写死在下面：
 *   **表自己的 extent 不进这张表**（否则"表自己的簇谁来记账"是循环论证）。
 *   它的旧版本走提交路径通用的 old_cluster 回收（阶段 E 的既有机制）。
 *
 * 崩溃一致：盘上真值仍是元数据对象图；表只是它的**派生索引**。崩在任何位置都只会
 *   漏释放（表偏旧 ⇒ 多留几簇），不会错误释放；挂载期发现表缺失/损坏 ⇒ 按对象图重建。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"

/* ==========================================================================
 * 1. 几何与内容缓冲
 * ========================================================================== */

/** 每片容纳的条目数（4 KiB 簇 = (4088 − 72 对象头 − 48 容器头) / 16 = 248）。 */
static uint32_t refc_rows_per_shard(const stfs_meta_context_t *ctx)
{
    uint32_t r = STFS_META_REFCOUNT_SHARD_ROWS(ctx->payload_bytes - STFS_META_OBJECT_HEAD_BYTES);

    return (r == 0u) ? 1u : r;
}

static uint32_t refc_shard_count_of(const stfs_meta_context_t *ctx, uint32_t rows)
{
    uint32_t r = refc_rows_per_shard(ctx);

    return (rows == 0u) ? 0u : ((rows + r - 1u) / r);
}


/** 根索引载荷长度（容器头 + total_rows/reserved0 + 分片指针）。 */
static uint32_t refc_root_payload_len(uint32_t shards)
{
    return (uint32_t)offsetof(stfs_meta_refcount_root_t, shard) +
           shards * (uint32_t)sizeof(stfs_cluster_t);
}

/*
 * 内容缓冲：与主体表同一条惯例 —— 借**对象读缓冲**的尾部（提交期间它是空闲的）。
 * 布局（偏移单位 = 一个簇载荷）：
 *   [0 .. 1+DIRTY_MAX)              主体表的分片 / 根索引（subject.c 已占用）
 *   [1+DIRTY_MAX ..)                引用计数表的根索引 + 分片（本文件）
 * 为什么不去新要一块内存：40 是 freestanding、零动态分配，对象读缓冲本来就是"空闲时借来
 * 组装内容"的既有通道；再加一块调用方内存只会多一个"能不能跑"的接线项。
 */
static uint8_t *refc_content(const stfs_meta_context_t *ctx, uint32_t slot)
{
    uint32_t base = 1u + STFS_META_SUBJECT_DIRTY_MAX + 1u;

    return ctx->obj_scratch + (size_t)(base + slot) * (size_t)ctx->payload_bytes;
}

static stfs_meta_refc_table_t *refc_t(stfs_meta_context_t *ctx)
{
    return &stfs_meta_ctx_i(ctx)->refcount;
}

static const stfs_meta_refc_table_t *refc_tc(const stfs_meta_context_t *ctx)
{
    return &stfs_meta_ctx_i(ctx)->refcount;
}

/* ==========================================================================
 * 2. 开关 / 内存 / 诊断读数
 * ========================================================================== */

stfs_status_t stfs_meta_refcount_enable(stfs_meta_context_t *ctx,
                                        stfs_meta_refc_entry_t *entries, uint32_t capacity)
{
    stfs_meta_refc_rc_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (entries == NULL || capacity == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_refc_init(refc_t(ctx), entries, capacity, ctx->storage.cluster_count);
    if (rc != STFS_META_REFC_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    stfs_meta_ctx_i(ctx)->refcount_entries = entries;
    stfs_meta_ctx_i(ctx)->refcount_capacity = capacity;
    stfs_meta_ctx_i(ctx)->refcount_on = 1u;
    return STFS_OK;
}

void stfs_meta_refcount_disable(stfs_meta_context_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    stfs_meta_ctx_i(ctx)->refcount_on = 0u;
    stfs_meta_ctx_i(ctx)->refcount_txn_active = 0u;
}

uint32_t stfs_meta_refcount_enabled(const stfs_meta_context_t *ctx)
{
    if (ctx == NULL) {
        return 0u;
    }
    return stfs_meta_ctx_i(ctx)->refcount_on;
}

stfs_status_t stfs_meta_refcount_rehome(stfs_meta_context_t *ctx,
                                        stfs_meta_refc_entry_t *entries, uint32_t capacity)
{
    stfs_meta_refc_rc_t rc;

    if (ctx == NULL || stfs_meta_ctx_i(ctx)->refcount_on == 0u) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_refc_rehome(refc_t(ctx), entries, capacity);
    if (rc == STFS_META_REFC_NO_SPACE) {
        return STFS_ERR_NO_SPACE;
    }
    if (rc != STFS_META_REFC_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    stfs_meta_ctx_i(ctx)->refcount_entries = entries;
    stfs_meta_ctx_i(ctx)->refcount_capacity = capacity;
    return STFS_OK;
}

uint32_t stfs_meta_refcount_live_count(const stfs_meta_context_t *ctx)
{
    return stfs_meta_refc_live_count(refc_tc(ctx));
}

uint64_t stfs_meta_refcount_live_clusters(const stfs_meta_context_t *ctx)
{
    return stfs_meta_refc_live_clusters(refc_tc(ctx));
}

stfs_status_t stfs_meta_refcount_check(const stfs_meta_context_t *ctx)
{
    stfs_meta_refc_rc_t rc = stfs_meta_refc_check(refc_tc(ctx));

    return (rc == STFS_META_REFC_OK) ? STFS_OK : STFS_ERR_CORRUPT;
}
/* ==========================================================================
 * 3. 装载（挂载期）
 * ========================================================================== */

stfs_status_t stfs_meta_refcount_load(stfs_meta_context_t *ctx)
{
    stfs_meta_object_head_t oh;
    const uint8_t *pl = NULL;
    const stfs_meta_refcount_root_t *rh;
    stfs_cluster_t shards[STFS_META_REFCOUNT_DIRTY_MAX];
    uint32_t nshard;
    uint32_t shard_total;
    uint32_t i;
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (stfs_meta_ctx_i(ctx)->refcount_on == 0u) {
        return STFS_OK;
    }
    stfs_meta_refc_reset(refc_t(ctx));
    stfs_meta_ctx_i(ctx)->refcount_shard_count = 0u;
    memset(stfs_meta_ctx_i(ctx)->refcount_shard, 0, sizeof(stfs_meta_ctx_i(ctx)->refcount_shard));
    /*
     * 0 = 没有表：两种正常来源——(a) v3 旧卷（扩展里没这个字段，已被规范化成 0），
     * (b) 引用计数在本卷上从没写过。两种都**不是错误**：表为空，由调用方决定要不要重建。
     */
    if (ctx->ledger.refcount_table_cluster == 0u) {
        return STFS_OK;
    }
    rc = stfs_meta_object_load(ctx, ctx->ledger.refcount_table_cluster,
                               ctx->ledger.refcount_table_clusters,
                               (uint32_t)STFS_META_OBJ_REFCOUNT_TABLE, &oh, &pl);
    if (rc != STFS_OK || pl == NULL) {
        return STFS_ERR_CORRUPT;   /* 指针在、内容读不出 ⇒ 真损坏（上层可选择重建） */
    }
    if (oh.owner_a != (uint32_t)STFS_META_REFCOUNT_ROLE_ROOT) {
        return STFS_ERR_CORRUPT;
    }
    rh = (const stfs_meta_refcount_root_t *)(const void *)pl;
    if (oh.payload_len < (uint32_t)offsetof(stfs_meta_refcount_root_t, shard) ||
        stfs_meta_table_head_check(&rh->head, (uint32_t)STFS_META_OBJ_REFCOUNT_TABLE,
                                   (uint32_t)sizeof(stfs_cluster_t), rh->head.capacity,
                                   oh.payload_len) != STFS_OK) {
        return STFS_ERR_CORRUPT;
    }
    if (rh->reserved0 != 0u) {
        return STFS_ERR_CORRUPT;
    }
    nshard = rh->head.count;
    if (nshard > STFS_META_REFCOUNT_DIRTY_MAX ||
        (uint64_t)offsetof(stfs_meta_refcount_root_t, shard) +
                (uint64_t)nshard * (uint64_t)sizeof(stfs_cluster_t) >
            (uint64_t)oh.payload_len) {
        return STFS_ERR_CORRUPT;   /* 分片数越界 / 指针区溢出载荷 */
    }
    for (i = 0u; i < nshard; i++) {
        shards[i] = rh->shard[i];
    }
    shard_total = rh->total_rows;
    /* 逐片装载。★每片读完必须立刻把条目拷出：下一次 object_load 会冲掉同一块 obj_scratch。 */
    for (i = 0u; i < nshard; i++) {
        stfs_meta_object_head_t sh_oh;
        const uint8_t *sh_pl = NULL;
        const stfs_meta_refcount_shard_t *sh;
        uint32_t r;

        if (shards[i] == 0u) {
            return STFS_ERR_CORRUPT;
        }
        rc = stfs_meta_object_load(ctx, shards[i], 1u, (uint32_t)STFS_META_OBJ_REFCOUNT_TABLE,
                                   &sh_oh, &sh_pl);
        if (rc != STFS_OK || sh_pl == NULL) {
            return STFS_ERR_CORRUPT;
        }
        if (sh_oh.owner_a != (uint32_t)STFS_META_REFCOUNT_ROLE_SHARD) {
            return STFS_ERR_CORRUPT;
        }
        sh = (const stfs_meta_refcount_shard_t *)(const void *)sh_pl;
        if (sh_oh.payload_len < STFS_META_TABLE_HEAD_BYTES ||
            stfs_meta_table_head_check(&sh->head, (uint32_t)STFS_META_OBJ_REFCOUNT_TABLE,
                                       STFS_META_REFCOUNT_ENTRY_BYTES, sh->head.capacity,
                                       sh_oh.payload_len) != STFS_OK) {
            return STFS_ERR_CORRUPT;
        }
        for (r = 0u; r < sh->head.count; r++) {
            const stfs_meta_refcount_entry_t *e = &sh->rows[r];
            /* 盘上存的是 refs 的**总和** ⇒ 直接按总数建立（不做 retain N 次，见 refcount.c）。 */
            stfs_meta_refc_rc_t trc = stfs_meta_refc_load_entry(refc_t(ctx), e->first,
                                                               e->clusters, e->refs);

            if (trc == STFS_META_REFC_NO_SPACE) {
                return STFS_ERR_BUFFER_TOO_SMALL;   /* 表比调用方给的内存还大：如实拒绝 */
            }
            if (trc != STFS_META_REFC_OK) {
                return STFS_ERR_CORRUPT;
            }
        }
    }
    /* 跨片总数与根索引自述必须一致（少一条/多一条都是坏表，不猜）。 */
    if (refc_t(ctx)->count != shard_total) {
        return STFS_ERR_CORRUPT;
    }
    memcpy(stfs_meta_ctx_i(ctx)->refcount_shard, shards, sizeof(shards));
    stfs_meta_ctx_i(ctx)->refcount_shard_count = nshard;
    if (stfs_meta_refc_check(refc_tc(ctx)) != STFS_META_REFC_OK) {
        return STFS_ERR_CORRUPT;
    }
    stfs_meta_ctx_i(ctx)->refcount.dirty = 0u;   /* 刚读进来的表与盘上一致 */
    return STFS_OK;
}

/* ==========================================================================
 * 4. 重建（挂载期；表缺失或损坏时的唯一真值来源）
 * ==========================================================================
 *
 * 用**同一次遍历**（`stfs_meta_alloc_walk_used`）把对象图里每一处引用报一遍 ⇒ 每报一次就是一条
 * 入边。同一 extent 被多个根引用会被报多次（COW 克隆/快照共享天然得到多计数）——这正是要的。
 * 保留区（STFS_META_USED_RESERVED）不是任何对象的引用 ⇒ 一条都不记。
 * 引用计数表自己的 extent 不会被这道遍历报出来（它只经总账扩展可达，遍历不进去）⇒ 自举无递归。
 */
typedef struct refc_rebuild_cookie {
    stfs_meta_context_t *ctx;
    uint32_t overflow;      /* 1 = 表装不下被截断（如实上报，绝不假装完整） */
    uint32_t edges;
} refc_rebuild_cookie_t;

static stfs_status_t refc_rebuild_emit(void *cookie, stfs_cluster_t first, uint32_t count,
                                       uint32_t kind)
{
    refc_rebuild_cookie_t *c = (refc_rebuild_cookie_t *)cookie;
    stfs_meta_refc_rc_t rc;

    if (kind == (uint32_t)STFS_META_USED_RESERVED) {
        return STFS_OK;   /* 保留区：不是"谁引用了它"，是"谁都不许用" */
    }
    rc = stfs_meta_refc_retain(refc_t(c->ctx), first, count);
    if (rc == STFS_META_REFC_NO_SPACE) {
        c->overflow = 1u;
        return STFS_OK;   /* 继续把遍历走完，让调用方拿到"不完整"的读数 */
    }
    if (rc != STFS_META_REFC_OK) {
        return STFS_ERR_CORRUPT;
    }
    c->edges += 1u;
    return STFS_OK;
}

stfs_status_t stfs_meta_refcount_rebuild(stfs_meta_context_t *ctx)
{
    refc_rebuild_cookie_t ck;
    stfs_meta_used_extent_stats_t ws;
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (stfs_meta_ctx_i(ctx)->refcount_on == 0u) {
        return STFS_OK;
    }
    /*
     * ★task-190：**视图挂载上不做重建**。
     *
     * 原因不是"麻烦"，是**结果会错**：重建走 `stfs_meta_alloc_walk_used()`，它的"当前主体根"
     * 取自 `ctx->ledger.subject_table_cluster` —— 视图挂载上那是**视图根**（子卷/快照那一版）。
     * 按它重建出来的表只覆盖那一支：主卷的活对象、别的子卷的边全不在表里；表写回盘之后
     * 那些边再没人记账 ⇒ 之后任何一次"减到 0 就回收"都可能落到活数据上。
     *
     * 正确顺序（也是产品要的）：**在活动层挂载上启用一次**把表落盘，此后视图挂载只要
     * `stfs_meta_refcount_load()` 装载那张表（本函数就不会被调到）。表缺口时如实拒绝。
     */
    if (ctx->view_snapshot != 0u || ctx->view_subvol != 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    stfs_meta_refc_reset(refc_t(ctx));
    memset(&ck, 0, sizeof(ck));
    ck.ctx = ctx;
    memset(&ws, 0, sizeof(ws));
    ws.struct_size = (uint32_t)sizeof(ws);
    rc = stfs_meta_alloc_walk_used((stfs_handle_t)(uintptr_t)ctx, refc_rebuild_emit, &ck, &ws);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ck.overflow != 0u) {
        /* 表比调用方内存小：如实拒绝（不返回一张"看起来完整"的半张表）。 */
        stfs_meta_refc_reset(refc_t(ctx));
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (stfs_meta_refc_check(refc_tc(ctx)) != STFS_META_REFC_OK) {
        return STFS_ERR_CORRUPT;
    }
    /* 重建出来的表与盘上未必一致（盘上可能没有表 / 表偏旧）⇒ 标脏，下一次提交写回。 */
    stfs_meta_ctx_i(ctx)->refcount.dirty = 1u;
    return STFS_OK;
}

/* ==========================================================================
 * 5. 边操作（供 cow.c / snapshot.c / subvol.c 调用）
 * ========================================================================== */

stfs_status_t stfs_meta_refcount_retain_edge(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                             uint32_t clusters)
{
    stfs_meta_refc_rc_t rc;

    if (ctx == NULL || stfs_meta_ctx_i(ctx)->refcount_on == 0u) {
        return STFS_OK;   /* 开关关 ⇒ 零行为（不是错误） */
    }
    if (first == 0u || clusters == 0u) {
        return STFS_OK;   /* 没有 extent 就没有边（空对象不是引用） */
    }
    rc = stfs_meta_refc_retain(refc_t(ctx), first, clusters);
    if (rc == STFS_META_REFC_NO_SPACE) {
        return STFS_ERR_NO_SPACE;
    }
    return (rc == STFS_META_REFC_OK) ? STFS_OK : STFS_ERR_CORRUPT;
}

stfs_status_t stfs_meta_refcount_release_edge(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                              uint32_t clusters, uint32_t *out_refs)
{
    stfs_meta_refc_rc_t rc;

    if (out_refs != NULL) {
        *out_refs = 0u;
    }
    if (ctx == NULL || stfs_meta_ctx_i(ctx)->refcount_on == 0u) {
        return STFS_ERR_NOT_SUPPORTED;   /* 关着的时候不要用计数判回收（调用方走老路） */
    }
    if (first == 0u || clusters == 0u) {
        return STFS_OK;
    }
    rc = stfs_meta_refc_release(refc_t(ctx), first, clusters, out_refs);
    if (rc == STFS_META_REFC_UNDERFLOW) {
        /* 双释放：这是**正确性事故**，必须响（不许当成"已经放过了"吞掉）。 */
        return STFS_ERR_CORRUPT;
    }
    return (rc == STFS_META_REFC_OK) ? STFS_OK : STFS_ERR_CORRUPT;
}

/* ==========================================================================
 * 6. 提交期：stage（排对象）/ fill（计数 + 序列化）/ abort / end
 * ==========================================================================
 *
 * 顺序（改错顺序就是破坏原子性）：
 *   A1b  stage  —— 把根索引 + 分片排进改动集（条目数按"现有 + 本次对象数 + 余量"**估**出来，
 *                  只用来定对象大小；真实条目在 fill 时才知道）；
 *   B    build  —— cow.c 的镜像组装阶段给这两个 mirror 物化**占位**载荷（长度 = 终态长度）；
 *   A2b  alloc  —— 分配 1 簇区间（沿用既有分配路径）；
 *   B3   fill   —— 把所有新对象的 extent retain 进表（**走 undo 事务**），然后把真实条目写进
 *                  已分配的内容缓冲并重算对象头。长度与占位一致 ⇒ 簇数不变。
 *   D    提交点 —— 成功后 end（事务提交、采纳新分片簇号）；失败则 abort（逐位回滚，不释放任何簇）。
 *
 * 为什么余量是常数而不是精确值：stage 时还不知道 A2b 会分配几个对象（主体表根/分片的簇数要
 * 到 B 之后才有），但"每个对象恰好新增一条入边"是确定的 ⇒ 用 edit->object_count + 余量估，
 * 多了只是分片里多几个空槽（合法，head.count 才是权威），少了就是错。
 */

stfs_status_t stfs_meta_refcount_stage(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit,
                                       uint32_t *out_staged)
{
    uint32_t live;
    uint32_t est;
    uint32_t shards;
    uint32_t i;
    stfs_meta_edit_object_t *o;

    if (out_staged != NULL) {
        *out_staged = 0u;
    }
    if (ctx == NULL || edit == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    stfs_meta_ctx_i(ctx)->refcount_staged = 0u;
    if (stfs_meta_ctx_i(ctx)->refcount_on == 0u) {
        return STFS_OK;   /* 开关关 ⇒ 一个对象都不排（与引入前逐字相同） */
    }
    live = refc_t(ctx)->count;
    est = live + edit->object_count + STFS_META_REFCOUNT_STAGE_SLACK;
    shards = refc_shard_count_of(ctx, est);
    if (shards == 0u) {
        shards = 1u;       /* 空表也要有根：指针非 0 才有"这卷有表"这个事实 */
    }
    if (shards > STFS_META_REFCOUNT_DIRTY_MAX) {
        return STFS_ERR_TXN_TOO_LARGE;   /* 规模超预算：如实拒绝，不静默丢条目 */
    }
    if (edit->object_count + 1u + shards > STFS_META_EDIT_MAX_OBJECTS) {
        return STFS_ERR_TXN_TOO_LARGE;
    }
    stfs_meta_ctx_i(ctx)->refcount_est_rows = est;
    /* --- 根索引 --- */
    o = &edit->objects[edit->object_count];
    memset(o, 0, sizeof(*o));
    o->content = refc_content(ctx, 0u);
    o->content_bytes = ctx->payload_bytes;
    o->mirror = (uint32_t)STFS_META_MIRROR_REFCOUNT_ROOT;
    o->ledger_field = (uint32_t)STFS_META_LFIELD_REFCOUNT;
    o->subject_mode = (uint32_t)STFS_META_SUBJ_NONE;
    o->subject_index = -1;
    o->desc.kind = (uint32_t)STFS_META_OBJ_REFCOUNT_TABLE;
    o->desc.id = 1u;
    o->desc.gen = 1u;
    o->desc.epoch = ctx->ledger.epoch;
    o->desc.owner_a = (uint32_t)STFS_META_REFCOUNT_ROLE_ROOT;
    o->old_cluster = ctx->ledger.refcount_table_cluster;
    o->old_clusters = ctx->ledger.refcount_table_clusters;
    edit->object_count += 1u;
    /* --- 分片 --- */
    for (i = 0u; i < shards; i++) {
        o = &edit->objects[edit->object_count];
        memset(o, 0, sizeof(*o));
        o->content = refc_content(ctx, 1u + i);
        o->content_bytes = ctx->payload_bytes;
        o->mirror = (uint32_t)STFS_META_MIRROR_REFCOUNT_SHARD;
        o->ledger_field = (uint32_t)STFS_META_LFIELD_NONE;
        o->subject_mode = (uint32_t)STFS_META_SUBJ_NONE;
        o->subject_index = -1;
        o->desc.kind = (uint32_t)STFS_META_OBJ_REFCOUNT_TABLE;
        o->desc.id = 1u;
        o->desc.gen = 1u;
        o->desc.epoch = ctx->ledger.epoch;
        o->desc.owner_a = (uint32_t)STFS_META_REFCOUNT_ROLE_SHARD;
        o->desc.owner_b = i;
        if (i < stfs_meta_ctx_i(ctx)->refcount_shard_count) {
            o->old_cluster = stfs_meta_ctx_i(ctx)->refcount_shard[i];
            o->old_clusters = 1u;
        }
        edit->object_count += 1u;
    }
    edit->ledger_dirty = 1u;   /* 根索引指针随本次提交换新 ⇒ 扩展必须重写 */
    stfs_meta_ctx_i(ctx)->refcount_staged = 1u + shards;
    if (out_staged != NULL) {
        *out_staged = 1u + shards;
    }
    return STFS_OK;
}

/** 把 payload 物化进对象内容（容器头 + 条目/指针），返回载荷长度。 */
static uint32_t refc_materialize(const stfs_meta_context_t *ctx, uint8_t *content,
                                 uint32_t kind_role, uint32_t shard_index)
{
    uint8_t *pp = content + STFS_META_OBJECT_HEAD_BYTES;
    uint32_t est = stfs_meta_ctx_i(ctx)->refcount_est_rows;
    uint32_t rows = refc_rows_per_shard(ctx);
    uint32_t total = refc_tc(ctx)->count;

    memset(pp, 0, ctx->payload_bytes);
    if (kind_role == (uint32_t)STFS_META_REFCOUNT_ROLE_ROOT) {
        stfs_meta_refcount_root_t *rh = (stfs_meta_refcount_root_t *)(void *)pp;
        uint32_t shards = 0u;
        uint32_t k;

        /* 分片数 = 本次 stage 出去的根之外的那些对象（取 est 推出来的同一个数）。 */
        shards = refc_shard_count_of(ctx, est);
        if (shards == 0u) {
            shards = 1u;
        }
        rh->head.magic = STFS_META_TABLE_MAGIC;
        rh->head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
        rh->head.version = STFS_META_FORMAT_VERSION;
        rh->head.kind = (uint32_t)STFS_META_OBJ_REFCOUNT_TABLE;
        rh->head.count = shards;
        rh->head.capacity =
            STFS_META_REFCOUNT_INDEX_SLOTS(ctx->payload_bytes - STFS_META_OBJECT_HEAD_BYTES);
        rh->total_rows = total;
        rh->reserved0 = 0u;
        for (k = 0u; k < shards; k++) {
            rh->shard[k] = 0u;   /* fill 时回填各分片的**新**簇号 */
        }
        return refc_root_payload_len(shards);
    }
    {
        stfs_meta_refcount_shard_t *sh = (stfs_meta_refcount_shard_t *)(void *)pp;
        uint32_t from = shard_index * rows;
        uint32_t cnt = (est > from) ? ((est - from > rows) ? rows : (est - from)) : 0u;
        uint32_t real = (total > from) ? ((total - from > cnt) ? cnt : (total - from)) : 0u;
        uint32_t k;

        sh->head.magic = STFS_META_TABLE_MAGIC;
        sh->head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
        sh->head.version = STFS_META_FORMAT_VERSION;
        sh->head.kind = (uint32_t)STFS_META_OBJ_REFCOUNT_TABLE;
        sh->head.count = real;
        sh->head.capacity = cnt;
        for (k = 0u; k < real; k++) {
            sh->rows[k].first = refc_tc(ctx)->entries[from + k].first;
            sh->rows[k].clusters = refc_tc(ctx)->entries[from + k].clusters;
            sh->rows[k].refs = refc_tc(ctx)->entries[from + k].refs;
        }
        return STFS_META_TABLE_HEAD_BYTES + cnt * STFS_META_REFCOUNT_ENTRY_BYTES;
    }
}

/*
 * 物化一个引用计数 mirror 对象（根索引或分片）：写容器头 + 条目/分片指针，再调 object_build。
 * **stage B 与 fill 都调它**：两次的载荷长度只由 refcount_est_rows 决定（条目数也只影响
 * head.count，不影响长度）⇒ 占位与终态的簇数必然相同，A2b 的分配因此不会错位。
 */
stfs_status_t stfs_meta_refcount_build_mirror(stfs_meta_context_t *ctx,
                                              stfs_meta_edit_object_t *o,
                                              const stfs_meta_edit_t *edit)
{
    uint32_t plen;
    stfs_status_t rc;

    plen = refc_materialize(ctx, o->content, o->desc.owner_a, o->desc.owner_b);
    if (o->mirror == (uint32_t)STFS_META_MIRROR_REFCOUNT_ROOT && edit != NULL) {
        /* 分片指针：分片对象分配好之后（fill）写**新**簇号；stage B 时它们还是 0（占位）。 */
        stfs_meta_refcount_root_t *rh =
            (stfs_meta_refcount_root_t *)(void *)(o->content + STFS_META_OBJECT_HEAD_BYTES);
        uint32_t k;

        for (k = 0u; k < edit->object_count; k++) {
            const stfs_meta_edit_object_t *so = &edit->objects[k];

            if (so->mirror == (uint32_t)STFS_META_MIRROR_REFCOUNT_SHARD &&
                so->desc.owner_b < rh->head.count && so->new_cluster != 0u) {
                rh->shard[so->desc.owner_b] = so->new_cluster;
            }
        }
    }
    rc = stfs_meta_object_build(&o->desc, o->content + STFS_META_OBJECT_HEAD_BYTES, plen,
                                o->content, o->content_bytes, ctx->payload_bytes, &o->clusters);
    if (rc != STFS_OK) {
        return rc;
    }
    if (o->clusters != 1u) {
        return STFS_ERR_CORRUPT;   /* 1 簇对象的构造前提被破坏：不落半张表 */
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_refcount_fill(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit)
{
    stfs_meta_refc_rc_t trc;
    uint32_t i;
    stfs_status_t rc;

    if (ctx == NULL || edit == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_meta_ctx_i(ctx)->refcount_on == 0u || stfs_meta_ctx_i(ctx)->refcount_staged == 0u) {
        return STFS_OK;
    }
    trc = stfs_meta_refc_txn_begin(&stfs_meta_ctx_i(ctx)->refcount_txn, refc_t(ctx));
    if (trc != STFS_META_REFC_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    stfs_meta_ctx_i(ctx)->refcount_txn_active = 1u;
    /* 1) 本次提交写下的每个新对象都是**一条入边**（表自己的对象除外：自举口径）。 */
    for (i = 0u; i < edit->object_count; i++) {
        const stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->mirror == (uint32_t)STFS_META_MIRROR_REFCOUNT_ROOT ||
            o->mirror == (uint32_t)STFS_META_MIRROR_REFCOUNT_SHARD) {
            continue;
        }
        if (o->new_cluster == 0u || o->clusters == 0u) {
            continue;
        }
        trc = stfs_meta_refc_txn_retain(&stfs_meta_ctx_i(ctx)->refcount_txn,
                                        o->new_cluster, o->clusters);
        if (trc != STFS_META_REFC_OK) {
            return (trc == STFS_META_REFC_NO_SPACE) ? STFS_ERR_NO_SPACE : STFS_ERR_CORRUPT;
        }
    }
    /* 2) 把真实条目写进已分配的内容缓冲（长度与占位一致 ⇒ 簇数不变）。 */
    for (i = 0u; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->mirror != (uint32_t)STFS_META_MIRROR_REFCOUNT_ROOT &&
            o->mirror != (uint32_t)STFS_META_MIRROR_REFCOUNT_SHARD) {
            continue;
        }
        rc = stfs_meta_refcount_build_mirror(ctx, o, edit);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_refcount_commit_abort(stfs_meta_context_t *ctx)
{
    if (ctx == NULL || stfs_meta_ctx_i(ctx)->refcount_txn_active == 0u) {
        return STFS_OK;
    }
    stfs_meta_ctx_i(ctx)->refcount_txn_active = 0u;
    (void)stfs_meta_refc_txn_rollback(&stfs_meta_ctx_i(ctx)->refcount_txn);
    return STFS_OK;
}

stfs_status_t stfs_meta_refcount_commit_end(stfs_meta_context_t *ctx,
                                            const stfs_meta_edit_t *edit)
{
    uint32_t i;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_meta_ctx_i(ctx)->refcount_on == 0u || stfs_meta_ctx_i(ctx)->refcount_txn_active == 0u) {
        return STFS_OK;
    }
    stfs_meta_ctx_i(ctx)->refcount_txn_active = 0u;
    (void)stfs_meta_refc_txn_commit(&stfs_meta_ctx_i(ctx)->refcount_txn);
    /* 采纳新分片簇号（提交点已过 ⇒ 现在写才算数）。 */
    if (edit != NULL) {
        uint32_t n = 0u;

        memset(stfs_meta_ctx_i(ctx)->refcount_shard, 0,
               sizeof(stfs_meta_ctx_i(ctx)->refcount_shard));
        for (i = 0u; i < edit->object_count; i++) {
            const stfs_meta_edit_object_t *o = &edit->objects[i];

            if (o->mirror == (uint32_t)STFS_META_MIRROR_REFCOUNT_SHARD &&
                o->desc.owner_b < STFS_META_REFCOUNT_DIRTY_MAX) {
                stfs_meta_ctx_i(ctx)->refcount_shard[o->desc.owner_b] = o->new_cluster;
                if (o->desc.owner_b + 1u > n) {
                    n = o->desc.owner_b + 1u;
                }
            }
        }
        stfs_meta_ctx_i(ctx)->refcount_shard_count = n;
    }
    stfs_meta_ctx_i(ctx)->refcount.dirty = 0u;
    return STFS_OK;
}
/*
 * 挂载期总入口：给内存 → 启用 → 装载 → （表缺失/损坏时）按对象图重建。
 *
 * 为什么单独一个入口而不是塞进 stfs_meta_volume_open：open 的选项结构里没有"条目内存"这一项，
 * 加它要动 05/驱动侧的调用面（本批的交付边界是 40/70）。调用方（测试 / 将来的装配层）在
 * open 成功之后立刻调它一次即可，语义与"挂载期建表"完全一致；接线点如实在 README 登记。
 *
 * 返回 BUFFER_TOO_SMALL 时表已被清空（不会留半张表）——调用方可以选择 rehome 后再调一次。
 */
stfs_status_t stfs_meta_refcount_attach(stfs_meta_context_t *ctx,
                                        stfs_meta_refc_entry_t *entries, uint32_t capacity)
{
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /*
     * ★task-190：**本 ctx 上已经有一张活的表 ⇒ 直接用它**（不重新装载、不重建）。
     *
     * 为什么需要这条早退：可写子卷视图的硬前置是"引用计数开着"，而调用方的顺序天然是
     * 「活动层挂载 → 启用（建表/表进内存）→ 关闭 → 挂子卷视图 → 再启用一次」。第二次启用若
     * 照老路"装载/重建"，就会在**视图上下文**里重建（`alloc_walk_used` 的根是视图根，只能
     * 覆盖一支 ⇒ 见 `stfs_meta_refcount_rebuild` 的守卫，如实拒绝）。而内存里那张表本来就是
     * **同一份 ctx 维护的当前状态**（写路径每次提交都在更新它）⇒ 它比盘上那份更新，直接用才对。
     *
     * 默认路径不变：没有表（首次启用）时 `live_count == 0` ⇒ 下面照旧装载/重建。
     */
    if (stfs_meta_ctx_i(ctx)->refcount_entries == entries &&
        stfs_meta_ctx_i(ctx)->refcount_capacity == capacity &&
        stfs_meta_refcount_live_count(ctx) > 0u) {
        stfs_meta_ctx_i(ctx)->refcount_on = 1u;   /* 重新启用同一份内存 ⇒ 表原样还在 */
        return STFS_OK;
    }
    rc = stfs_meta_refcount_enable(ctx, entries, capacity);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        /* 还没有元数据表：没有对象图可记账。表指针为 0，等建表后的第一次提交。 */
        return STFS_OK;
    }
    rc = stfs_meta_refcount_load(ctx);
    if (rc == STFS_OK && ctx->ledger.refcount_table_cluster != 0u &&
        stfs_meta_ctx_i(ctx)->refcount.dirty == 0u) {
        return STFS_OK;   /* 盘上的表是干净的：直接用（不必重走全卷遍历） */
    }
    /*
     * 走到这里有两种正常来源：
     *   · v3 旧卷 / 首次启用 ⇒ 表指针为 0（load 成功但没表）；
     *   · 表损坏/读不出 ⇒ load 失败。
     * 两种都用对象图重建（唯一真值），并标脏让下一次提交把表写回去。
     */
    rc = stfs_meta_refcount_rebuild(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->read_only != 0u) {
        /* 只读挂载：表在内存里可用，但写不回去——如实保持脏位（下次可写挂载会重写）。 */
        return STFS_OK;
    }
    return STFS_OK;
}

/* 公开的字节形态入口（task-208）：05 只认字节，不 include 包内头。
 * 唯一真值是 `sizeof(stfs_meta_refc_entry_t)`（16 B）⇒ 不在这里写死数字。 */
stfs_status_t stfs_meta_refcount_attach_bytes(stfs_meta_context_t *ctx, void *entries,
                                              uint32_t entries_bytes)
{
    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (entries == NULL || entries_bytes < (uint32_t)sizeof(stfs_meta_refc_entry_t) ||
        (entries_bytes % (uint32_t)sizeof(stfs_meta_refc_entry_t)) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    return stfs_meta_refcount_attach(ctx, (stfs_meta_refc_entry_t *)entries,
                                     entries_bytes / (uint32_t)sizeof(stfs_meta_refc_entry_t));
}
/* ==========================================================================
 * 7. 冻结视图整棵的边：建快照/克隆 retain，销毁 release（详见 ledger.c 的 walk_root）
 * ==========================================================================
 */
static stfs_status_t refc_root_retain_cb(void *cookie, stfs_cluster_t first, uint32_t count)
{
    return stfs_meta_refcount_retain_edge((stfs_meta_context_t *)cookie, first, count);
}

static stfs_status_t refc_root_release_cb(void *cookie, stfs_cluster_t first, uint32_t count)
{
    stfs_meta_context_t *ctx = (stfs_meta_context_t *)cookie;
    uint32_t refs = 1u;
    stfs_status_t rc;

    rc = stfs_meta_refcount_release_edge(ctx, first, count, &refs);
    if (rc != STFS_OK) {
        return rc;   /* 双释放/记账不一致：如实上抛（不吞） */
    }
#if defined(STFS_META_MUTANT_REFC_RELEASE_FREES)
    refs = 0u;   /* 变异：把"递减"短路成"直接释放" ⇒ 判据 ③ 必须因此变红 */
#endif
    if (refs == 0u) {
        stfs_status_t frc = stfs_meta_object_free(ctx, first, count);

        if (frc == STFS_OK) {
            (void)stfs_meta_refc_reap(&stfs_meta_ctx_i(ctx)->refcount, first, count);
        } else if (frc != STFS_ERR_NOT_SUPPORTED) {
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += count;
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_refcount_retain_root(stfs_meta_context_t *ctx, stfs_cluster_t root,
                                             uint32_t clusters)
{
    if (stfs_meta_ctx_i(ctx)->refcount_on == 0u || root == 0u || clusters == 0u) {
        return STFS_OK;
    }
    return stfs_meta_refcount_walk_root(ctx, root, clusters, refc_root_retain_cb, ctx, NULL);
}

stfs_status_t stfs_meta_refcount_release_root(stfs_meta_context_t *ctx, stfs_cluster_t root,
                                              uint32_t clusters)
{
    if (stfs_meta_ctx_i(ctx)->refcount_on == 0u || root == 0u || clusters == 0u) {
        return STFS_OK;
    }
    return stfs_meta_refcount_walk_root(ctx, root, clusters, refc_root_release_cb, ctx, NULL);
}
