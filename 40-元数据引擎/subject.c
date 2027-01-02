/*
 * subject.c — StFS 开发包 40（元数据引擎）：责任主体世代号、冻结与转换
 * ============================================================================
 *
 * 责任主体是**缓存一致性的最小权威粒度**（10-公共约定 §6）：任何缓存条目的
 * 有效性只由 `(kind, a, b) + 世代号` 决定，不由卷级或全局事务号决定。
 * 本文件因此只管三件事：
 *
 *   1. **世代号的权威**（`stfs_meta_subject_table_t` 镜像 + CoW 落盘）；
 *   2. **冻结**：进入 FROZEN 后新写入必须返回 `STFS_ERR_SUBJECT_FROZEN`，
 *      **不得静默接受**——否则会出现两个都"看起来有效"的主体（最坏情况）；
 *   3. **预算制增量转换**：`cursor` 断点支持中断续作；世代号在转换**完成**时
 *      递增**目标**主体，**不在**越线时递增（§6 移交裁定）。
 *
 * 一处容易做错的地方：**转换的游标必须落盘**。只放在内存里，则"中断"仅指同一
 * 进程内的让出；真正的断电/重挂载会从头开始。故每次转换推进都以一次
 * "主体表 + 总账"的原子提交收尾——代价是每次多写一个表对象，换来的是
 * "重挂载后从断点续作"。AC-40.7 用"重挂载后续作"正面钉住这条。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"

/*
 * ★ 长期能力（Lead 2026-11-13）：把 `-6`（CORRUPT）钉到具体返回点。**默认关闭**。
 * 用法：构建时加 `-DSTFS_META_TRACE_CORRUPT` ⇒ 每个 CORRUPT 返回点先打 `[CORRUPT] <file>:<行号>`，
 *   然后**照常返回**（不改语义）。宏包住 return：否则 `if (x) return ...;` 这种无花括号分支会变成
 *   两条语句 ⇒ return 无条件执行 ⇒ 语义被改。默认关：freestanding（驱动/T20）没有 stdio。
 */
#ifdef STFS_META_TRACE_CORRUPT
#include <stdio.h>
#define STFS_RET_CORRUPT()                                                     \
    do {                                                                       \
        (void)fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__);        \
        return STFS_ERR_CORRUPT;                                               \
    } while (0)
#else
#define STFS_RET_CORRUPT() return STFS_ERR_CORRUPT
#endif

/*
 * ★ 覆盖面补丁（Lead 2026-11-13）：`STFS_RET_CORRUPT()` 只替换 `return STFS_ERR_CORRUPT;`，
 *   **漏掉两类形态**：三元式（`cond ? rc : STFS_ERR_CORRUPT`）与强转式（`return (int32_t)STFS_ERR_CORRUPT;`）。
 *   这两个宏补上那两类，**不改控制流**（三元仍是三元、return 仍是 return）。
 *   `STFS_CORRUPT_CODE()` 是可嵌入表达式的**逗号式**：先打 trace，再取 CORRUPT 的值。
 */
#ifdef STFS_META_TRACE_CORRUPT
#define STFS_TRACE_CORRUPT()                                                   \
    (void)fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__)
#define STFS_CORRUPT_CODE()                                                    \
    (fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__), STFS_ERR_CORRUPT)
#else
#define STFS_TRACE_CORRUPT() ((void)0)
#define STFS_CORRUPT_CODE() STFS_ERR_CORRUPT
#endif

/* ==========================================================================
 * 1. 表访问（task-8 Phase2b：主体表 (kind,a,b)→row 哈希索引）
 * ==========================================================================
 * 为什么要有：stfs_meta_subject_index 原来对 subject_table.head.count 全表线性扫，
 *   create 2486 条时单阶段就 11,188 次调用 / 17,376,216 步；cow.c edit_find_subject
 *   还有另一条同形线性扫（14,914 次 / 23,180,710 步）⇒ create 随 N 超线性。
 * 结构（ctx 尾 stfs_meta_subj_idx_t，零分配）：
 *   · buckets[h] 链首、next[row] 链；存 row+1（0=空/链尾），ctx 清零即空表；
 *   · 键 = subject.kind / a / b（a/b 为 64 位，哈希吃全 32 位上下半）；**不含 gen**，
 *     与线性扫比较口径逐字一致（只比 kind/a/b）；DEAD 行也在索引里（线性扫也不滤状态）；
 *   · 完整索引覆盖 [0, head.count) 全部行 ⇒ 未命中 O(1) 直答 SUBJECT_UNKNOWN；
 *   · 重复键（若存在）在桶链里取最小 row，与线性扫"第一个命中"逐字一致。
 * 构建 / 失效：
 *   · 懒构建：valid==0 时在第一次查找里 build 一次 O(count)（计 builds/build_rows）；
 *   · 批量改行必须 invalidate：mirror_attach / chain_load / 回滚重载(tables_load) /
 *     batch_discard / 视图切根 root=0 / tables_create / 回滚失败置 count=0；
 *     调用点见 subject.c(本文件)、cow.c、batch.c、ledger.c；
 *   · 增量维护：仅在 cow.c edit_apply_subjects 追加新行（note_add）或复用 DEAD 行
 *     （旧键 note_remove + 新键 note_add）；
 *   · 行字段（obj_cluster/obj_clusters/gen/next/parent_folder_id/attrs_slot 等）变化
 *     不改 kind/a/b 键，无需动索引；
 *   · 行数 > STFS_META_SUBJ_IDX_ROWS(8192) 或 entries==NULL ⇒ 不建，退回线性扫
 *     （仍正确；linear_steps 会计数）；任何 note_* 发现索引与表不符 ⇒ 整表作废自愈。
 * ========================================================================== */

/** 键哈希（FNV-1a，吃满 kind/a/b 全部位；桶数 8192 为 2 的幂）。 */
static uint32_t subj_idx_hash(const stfs_subject_t *s)
{
    uint32_t h = 2166136261u;
    uint64_t a = s->a;
    uint64_t b = s->b;

    h = (h ^ s->kind) * 16777619u;
    h = (h ^ (uint32_t)a) * 16777619u;
    h = (h ^ (uint32_t)(a >> 32)) * 16777619u;
    h = (h ^ (uint32_t)b) * 16777619u;
    h = (h ^ (uint32_t)(b >> 32)) * 16777619u;
    return h & (STFS_META_SUBJ_IDX_BUCKETS - 1u);
}

static int subj_idx_build(stfs_meta_context_t *ctx)
{
    stfs_meta_ctx_internal_t *ci = stfs_meta_ctx_i(ctx);
    stfs_meta_subj_idx_t *ix = &ci->subj_idx;
    uint32_t n = ci->subject_table.head.count;
    uint32_t i;

    ix->valid = 0u;
    ix->count = 0u;
    if (n == 0u) {
        /* 空表也判完整：未命中可直接答 UNKNOWN（0 行，没有可扫的）。 */
        (void)memset(ix->buckets, 0, sizeof(ix->buckets));
        ix->valid = 1u;
        ix->builds += 1u;
        return 1;
    }
    if (ci->subject_table.entries == NULL || n > STFS_META_SUBJ_IDX_ROWS) {
        return 0;                       /* 超上限/无行内存：不建，调用方退回线性扫 */
    }
    (void)memset(ix->buckets, 0, sizeof(ix->buckets));
    for (i = 0u; i < n; i++) {
        uint32_t h = subj_idx_hash(&ci->subject_table.entries[i].subject);

        ix->next[i] = ix->buckets[h];
        ix->buckets[h] = i + 1u;
    }
    ix->count = n;
    ix->valid = 1u;
    ix->builds += 1u;
    ix->build_rows += (uint64_t)n;
    return 1;
}

void stfs_meta_subject_index_invalidate(stfs_meta_context_t *ctx)
{
    stfs_meta_subj_idx_t *ix;

    if (ctx == NULL) {
        return;
    }
    ix = &stfs_meta_ctx_i(ctx)->subj_idx;
    ix->valid = 0u;
    ix->count = 0u;
    /* Phase2c：行镜像可能被整批替换/回滚 ⇒ DEAD 行池同步作废，下一次使用前重建。 */
    stfs_meta_ctx_i(ctx)->dead_cache_ok = 0u;
    stfs_meta_ctx_i(ctx)->dead_rows = 0u;
    stfs_meta_ctx_i(ctx)->dead_list_n = 0u;
    stfs_meta_ctx_i(ctx)->dead_overflow = 0u;
    /* Phase2c：行镜像整批替换/回滚 ⇒ 脏分片提示作废（下次 stage_chain 全表校验一次）。 */
    stfs_meta_ctx_i(ctx)->subj_dirty_n = 0u;
    stfs_meta_ctx_i(ctx)->subj_dirty_flags = 0u;
}

/* task-8 Phase2c：脏分片提示（唯一实现；见 meta_internal.h 字段注释）。
 * 只在 row 写入点调用；row_index 必须已在 head.count 内（新行先 ++count 再 note）。 */
void stfs_meta_subject_dirty_reset(stfs_meta_context_t *ctx)
{
    if (ctx == NULL) { return; }
    stfs_meta_ctx_i(ctx)->subj_dirty_n = 0u;
    stfs_meta_ctx_i(ctx)->subj_dirty_flags = 0u;
}

void stfs_meta_subject_dirty_note(stfs_meta_context_t *ctx, uint32_t row_index)
{
    stfs_meta_ctx_internal_t *ci;
    uint32_t i, s, r;

    if (ctx == NULL) { return; }
    ci = stfs_meta_ctx_i(ctx);
    if ((ci->subj_dirty_flags & STFS_META_SUBJ_DIRTY_F_OK) == 0u) { return; }
    if (ci->subject_table.entries == NULL || row_index >= ci->subject_table.head.count) { return; }
    if ((ci->subj_dirty_flags & STFS_META_SUBJ_DIRTY_F_OVERFLOW) != 0u) { return; }
    r = stfs_meta_subject_rows_per_shard(ctx);
    s = row_index / r;
    if (s > 0xFFFFu) { ci->subj_dirty_flags |= STFS_META_SUBJ_DIRTY_F_OVERFLOW; return; }
    for (i = 0u; i < ci->subj_dirty_n; i++) {
        if ((uint32_t)ci->subj_dirty[i] == s) { return; }
    }
    if (ci->subj_dirty_n >= STFS_META_SUBJECT_DIRTY_MAX) {
        ci->subj_dirty_flags |= STFS_META_SUBJ_DIRTY_F_OVERFLOW;
        return;
    }
    ci->subj_dirty[ci->subj_dirty_n] = (uint16_t)s;
    ci->subj_dirty_n += 1u;
}

/* task-8 Phase2c：DEAD 行池（唯一实现；见 meta_internal.h 字段注释）。 */
void stfs_meta_subject_dead_reset(stfs_meta_context_t *ctx)
{
    if (ctx == NULL) { return; }
    stfs_meta_ctx_i(ctx)->dead_cache_ok = 0u;
    stfs_meta_ctx_i(ctx)->dead_rows = 0u;
    stfs_meta_ctx_i(ctx)->dead_list_n = 0u;
    stfs_meta_ctx_i(ctx)->dead_overflow = 0u;
}

void stfs_meta_subject_dead_sync(stfs_meta_context_t *ctx)
{
    stfs_meta_ctx_internal_t *ci;
    uint32_t i, n;

    if (ctx == NULL) { return; }
    ci = stfs_meta_ctx_i(ctx);
    n = (ci->subject_table.entries != NULL) ? ci->subject_table.head.count : 0u;
    if (ci->dead_cache_ok != 0u && ci->dead_rows <= n && ci->dead_list_n <= ci->dead_rows) {
        return;
    }
    memset(ci->dead_pos, 0, sizeof(ci->dead_pos));
    ci->dead_rows = 0u;
    ci->dead_list_n = 0u;
    ci->dead_overflow = 0u;
    for (i = 0u; i < n; i++) {
        if (ci->subject_table.entries[i].state != (uint32_t)STFS_SUBJECT_STATE_DEAD) { continue; }
        ci->dead_rows += 1u;
        if (i < STFS_META_SUBJ_DEAD_SLOTS && ci->dead_list_n < STFS_META_SUBJ_DEAD_SLOTS) {
            ci->dead_list[ci->dead_list_n] = (uint16_t)i;
            ci->dead_pos[i] = (uint16_t)(ci->dead_list_n + 1u);
            ci->dead_list_n += 1u;
        } else {
            ci->dead_overflow = 1u;
        }
    }
    ci->dead_cache_ok = 1u;
}

void stfs_meta_subject_dead_notify(stfs_meta_context_t *ctx, uint32_t row_index)
{
    stfs_meta_ctx_internal_t *ci;

    if (ctx == NULL) { return; }
    ci = stfs_meta_ctx_i(ctx);
    if (ci->dead_cache_ok == 0u) { return; }   /* 下次 dead_sync 从行镜像重建 */
    if (row_index < STFS_META_SUBJ_DEAD_SLOTS && ci->dead_pos[row_index] != 0u) { return; }
    ci->dead_rows += 1u;
    if (row_index < STFS_META_SUBJ_DEAD_SLOTS && ci->dead_list_n < STFS_META_SUBJ_DEAD_SLOTS) {
        ci->dead_list[ci->dead_list_n] = (uint16_t)row_index;
        ci->dead_pos[row_index] = (uint16_t)(ci->dead_list_n + 1u);
        ci->dead_list_n += 1u;
    } else {
        ci->dead_overflow = 1u;
    }
}

void stfs_meta_subject_dead_retire(stfs_meta_context_t *ctx, uint32_t row_index)
{
    stfs_meta_ctx_internal_t *ci;
    uint32_t pos;
    uint16_t last;

    if (ctx == NULL) { return; }
    ci = stfs_meta_ctx_i(ctx);
    if (ci->dead_cache_ok == 0u) { return; }
    if (row_index < STFS_META_SUBJ_DEAD_SLOTS && ci->dead_pos[row_index] != 0u) {
        pos = (uint32_t)ci->dead_pos[row_index] - 1u;
        last = ci->dead_list[ci->dead_list_n - 1u];
        ci->dead_list[pos] = last;
        ci->dead_pos[last] = (uint16_t)(pos + 1u);
        ci->dead_list_n -= 1u;
        ci->dead_pos[row_index] = 0u;
        if (ci->dead_rows > 0u) { ci->dead_rows -= 1u; }
    }
}

void stfs_meta_subject_index_note_add(stfs_meta_context_t *ctx,
                                      const stfs_subject_t *subject,
                                      uint32_t row_index)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_subj_idx_t *ix;
    uint32_t h;

    if (ctx == NULL || subject == NULL) {
        return;
    }
    ci = stfs_meta_ctx_i(ctx);
    ix = &ci->subj_idx;
    if (ix->valid == 0u) {
        return;                         /* 没有可用索引：不维护，下次查找重建 */
    }
    if (row_index >= STFS_META_SUBJ_IDX_ROWS || row_index >= ci->subject_table.head.count ||
        ci->subject_table.entries == NULL) {
        stfs_meta_subject_index_invalidate(ctx);   /* 装不下/越界：整表作废，绝不半索引 */
        return;
    }
    h = subj_idx_hash(subject);
    ix->next[row_index] = ix->buckets[h];
    ix->buckets[h] = row_index + 1u;
    ix->count += 1u;
}

void stfs_meta_subject_index_note_remove(stfs_meta_context_t *ctx,
                                         const stfs_subject_t *subject,
                                         uint32_t row_index)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_subj_idx_t *ix;
    uint32_t h, p, prev = 0u, guard = 0u;

    if (ctx == NULL || subject == NULL) {
        return;
    }
    ci = stfs_meta_ctx_i(ctx);
    ix = &ci->subj_idx;
    if (ix->valid == 0u) {
        return;
    }
    if (row_index >= STFS_META_SUBJ_IDX_ROWS) {
        stfs_meta_subject_index_invalidate(ctx);
        return;
    }
    h = subj_idx_hash(subject);
    p = ix->buckets[h];
    while (p != 0u && guard <= STFS_META_SUBJ_IDX_ROWS) {
        uint32_t ri = p - 1u;

        if (ri >= STFS_META_SUBJ_IDX_ROWS) {
            stfs_meta_subject_index_invalidate(ctx);
            return;
        }
        if (ri == row_index) {
            if (prev == 0u) {
                ix->buckets[h] = ix->next[ri];
            } else {
                ix->next[prev - 1u] = ix->next[ri];
            }
            ix->next[ri] = 0u;
            if (ix->count > 0u) {
                ix->count -= 1u;
            }
            return;
        }
        prev = p;
        p = ix->next[ri];
        guard += 1u;
    }
    /* 有效索引里找不到该行 ⇒ 表与索引已经不一致：整表作废，下次查找重建。 */
    stfs_meta_subject_index_invalidate(ctx);
}

stfs_status_t stfs_meta_subject_index(const stfs_meta_context_t *ctx,
                                      const stfs_subject_t *subject,
                                      uint32_t *out_index)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_subj_idx_t *ix;
    uint32_t i, n;

    if (ctx == NULL || subject == NULL || out_index == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (subject->kind == (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD) {
        /*
         * 坏道位图分片的世代号属于包 30（`BAD_SECTOR_SHARD` 主体由它维护）。
         * 本层不复制一份——两处各记一个世代号就是两处漂移点。
         */
        return STFS_ERR_SUBJECT_UNKNOWN;
    }
    ci = stfs_meta_ctx_i(ctx);
    ix = &ci->subj_idx;
    n = ci->subject_table.head.count;
    if (ix->valid == 0u) {
        if (subj_idx_build((stfs_meta_context_t *)(void *)ctx) == 1) {
            /* 建成了（可能空表）⇒ 继续走哈希 */
        }
    }
    if (ix->valid != 0u) {
        uint32_t best = 0xFFFFFFFFu;
        uint32_t p = ix->buckets[subj_idx_hash(subject)];
        uint32_t guard = 0u;
        int bad = 0;

        /* 桶链：若有重复键取最小 row（与线性扫首个命中一致）。 */
        while (p != 0u) {
            uint32_t ri = p - 1u;
            const stfs_meta_subject_entry_t *e;

            if (guard > STFS_META_SUBJ_IDX_ROWS || ri >= STFS_META_SUBJ_IDX_ROWS ||
                ri >= n || ci->subject_table.entries == NULL) {
                bad = 1;
                break;
            }
            e = &ci->subject_table.entries[ri];
            if (e->subject.kind == subject->kind && e->subject.a == subject->a &&
                e->subject.b == subject->b && ri < best) {
                best = ri;
            }
            p = ix->next[ri];
            guard += 1u;
        }
        if (bad == 0) {
            if (best != 0xFFFFFFFFu) {
                *out_index = best;
                ix->hits += 1u;
                return STFS_OK;
            }
            ix->misses += 1u;
            return STFS_ERR_SUBJECT_UNKNOWN;
        }
        /* 索引自相矛盾：作废后走线性兜底（绝不拿坏索引下结论）。 */
        stfs_meta_subject_index_invalidate((stfs_meta_context_t *)(void *)ctx);
    }
    /* 兜底：索引不可用（entries NULL / 行数超上限 / 刚作废且重建失败）时逐行扫。 */
    ix->fallback_lookups += 1u;
    if (ci->subject_table.entries == NULL) {
        return STFS_ERR_SUBJECT_UNKNOWN;
    }
    for (i = 0u; i < n; i++) {
        const stfs_meta_subject_entry_t *e = &ci->subject_table.entries[i];

        ix->linear_steps += 1u;
        if (e->subject.kind == subject->kind && e->subject.a == subject->a &&
            e->subject.b == subject->b) {
            *out_index = i;
            return STFS_OK;
        }
    }
    return STFS_ERR_SUBJECT_UNKNOWN;
}

stfs_status_t stfs_meta_subject_table_stage(stfs_meta_context_t *ctx,
                                            stfs_meta_edit_t *edit)
{
    if (ctx->tables_present == 0u && ctx->ledger.subject_table_cluster == 0u &&
        stfs_meta_ctx_i(ctx)->subject_table.head.count == 0u && stfs_meta_ctx_i(ctx)->subject_table.rows_capacity == 0u) {
        return STFS_ERR_INVALID_ARG; /* 表尚未就绪（建表走 stfs_meta_tables_create） */
    }
    /*
     * 这里只**表态**"本次提交要落主体表"；真正的对象（根索引 + 脏分片）在
     * `stfs_meta_edit_commit` 的阶段 A 之后由 `stfs_meta_subject_stage_chain` 组装——
     * 因为"哪些分片脏"要等主体更新应用到镜像之后才知道。
     */
    stfs_meta_ctx_i(ctx)->subject_table.head.epoch += 1u;
    edit->write_subject_table = 1u;
    edit->ledger_dirty = 1u;
    return STFS_OK;
}

/* ==========================================================================
 * 1b. C-46：主体表分片链（盘上根索引 + 每片 1 簇；内存镜像由调用方给）
 * ========================================================================== */

uint32_t stfs_meta_subject_rows_per_shard(const stfs_meta_context_t *ctx)
{
    uint32_t r = STFS_META_SUBJECT_SHARD_ROWS(ctx->payload_bytes);

    return (r == 0u) ? 1u : r;
}

uint32_t stfs_meta_subject_shard_count_of(const stfs_meta_context_t *ctx, uint32_t rows)
{
    uint32_t r = stfs_meta_subject_rows_per_shard(ctx);

    return (rows + r - 1u) / r;
}

/** 分片 s 的内容校验码（覆盖该片的行字节 + 行数；用来判"脏"）。
 * `total` 由调用方显式给出：装载阶段镜像的 `head.count` 可能尚未定稿
 * （半装状态），校验码不能依赖它，否则会读到错误的总行数。 */
static uint32_t subj_shard_crc(const stfs_meta_context_t *ctx, uint32_t total, uint32_t s)
{
    uint32_t r = stfs_meta_subject_rows_per_shard(ctx);
    uint32_t from = s * r;
    uint32_t cnt = (total - from > r) ? r : (total - from);

    if (cnt == 0u) {
        return 0u;
    }
    return stfs_sp_crc32c((const uint8_t *)(stfs_meta_ctx_i(ctx)->subject_table.entries + from),
                          (size_t)cnt * STFS_META_SUBJECT_ENTRY_BYTES) ^ cnt;
}

/** 分片对象的内容缓冲（从对象读缓冲尾部借：提交期间它是空闲的）。 */
static uint8_t *subj_shard_content(const stfs_meta_context_t *ctx, uint32_t i)
{
    return ctx->obj_scratch + (size_t)(1u + i) * (size_t)ctx->payload_bytes;
}

/** 根索引对象的内容缓冲。 */
static uint8_t *subj_root_content(const stfs_meta_context_t *ctx)
{
    return ctx->obj_scratch +
           (size_t)(1u + STFS_META_SUBJECT_DIRTY_MAX) * (size_t)ctx->payload_bytes;
}

/** 根索引载荷长度（容器头 + 行数 + 分片指针）。 */
static uint32_t subj_root_payload_len(uint32_t shards)
{
    return (uint32_t)offsetof(stfs_meta_subject_root_t, shard) +
           shards * (uint32_t)sizeof(stfs_cluster_t);
}

static uint32_t subj_object_clusters(uint32_t payload_len, uint32_t payload_bytes)
{
    return (uint32_t)(((uint64_t)payload_len + STFS_META_OBJECT_HEAD_BYTES +
                       payload_bytes - 1u) /
                      payload_bytes);
}

/** 把分片 s 的行 + 容器头写进 `content`（对象内容，载荷在 +72 处）；返回载荷长度。 */
static uint32_t subj_materialize_shard(const stfs_meta_context_t *ctx, uint32_t s,
                                       uint8_t *content)
{
    uint32_t r = stfs_meta_subject_rows_per_shard(ctx);
    uint32_t total = stfs_meta_ctx_i(ctx)->subject_table.head.count;
    uint32_t from = s * r;
    uint32_t cnt = (total - from > r) ? r : (total - from);
    uint8_t *pp = content + STFS_META_OBJECT_HEAD_BYTES;
    stfs_meta_subject_shard_t *sh = (stfs_meta_subject_shard_t *)(void *)pp;

    memset(pp, 0, ctx->payload_bytes);
    sh->head.magic = STFS_META_TABLE_MAGIC;
    sh->head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
    sh->head.version = STFS_META_FORMAT_VERSION;
    sh->head.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
    sh->head.count = cnt;
    sh->head.capacity = r;
    sh->head.reserved0 = 0u;
    if (cnt != 0u) {
        memcpy(sh->rows, stfs_meta_ctx_i(ctx)->subject_table.entries + from,
               (size_t)cnt * STFS_META_SUBJECT_ENTRY_BYTES);
    }
    return (uint32_t)sizeof(stfs_meta_table_head_t) +
           cnt * STFS_META_SUBJECT_ENTRY_BYTES;
}

stfs_status_t stfs_meta_subject_mirror_attach(stfs_meta_context_t *ctx)
{
    uint8_t *base;
    uint32_t bytes, ix_bytes, payload, rows_area, cap;

    stfs_meta_subject_index_invalidate(ctx);
    stfs_meta_ctx_i(ctx)->subject_table.entries = NULL;
    stfs_meta_ctx_i(ctx)->subject_table.rows_capacity = 0u;
    stfs_meta_ctx_i(ctx)->subject_chain.slots = NULL;
    stfs_meta_ctx_i(ctx)->subject_chain.slots_capacity = 0u;
    stfs_meta_ctx_i(ctx)->subject_chain.shard_count = 0u;
    stfs_meta_ctx_i(ctx)->subject_chain.cluster = 0u;
    stfs_meta_ctx_i(ctx)->subject_chain.clusters = 0u;

    if (ctx->payload_bytes <= STFS_META_TABLE_HEAD_BYTES + 8u) {
        return STFS_ERR_INVALID_ARG;
    }
    payload = ctx->payload_bytes;
    if (ctx->subject_row_memory != NULL && ctx->subject_row_bytes != 0u) {
        base = (uint8_t *)ctx->subject_row_memory;
        bytes = ctx->subject_row_bytes;
    } else if (ctx->stage_memory != NULL && stfs_meta_ctx_i(ctx)->stage_stride != 0u &&
               (uint64_t)(STFS_META_STAGE_SLOT_SUBJECT + 1u) * stfs_meta_ctx_i(ctx)->stage_stride <=
                   (uint64_t)ctx->stage_bytes) {
        base = ctx->stage_memory +
               (size_t)STFS_META_STAGE_SLOT_SUBJECT * (size_t)stfs_meta_ctx_i(ctx)->stage_stride;
        bytes = stfs_meta_ctx_i(ctx)->stage_stride;
    } else {
        return STFS_ERR_BUFFER_TOO_SMALL; /* 没有行内存：宁可拒，也不假装能装 */
    }
    /* 索引区取缓冲尾部约 1/33；每片 = `sizeof(stfs_meta_subject_slot_t)`（B7 后含 u64 首簇）。 */
    ix_bytes = (bytes / 33u + 7u) & ~7u;
    if (ix_bytes < 128u) {
        ix_bytes = 128u;
    }
    if (ix_bytes * 2u >= bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    /* 行区再留 1 簇：object_build 的整簇零填充不会写到索引区。 */
    if (bytes <= ix_bytes + payload + STFS_META_SUBJECT_MIRROR_OFFSET +
                     STFS_META_SUBJECT_ENTRY_BYTES) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    rows_area = bytes - ix_bytes - payload;
    cap = (rows_area - STFS_META_SUBJECT_MIRROR_OFFSET) / STFS_META_SUBJECT_ENTRY_BYTES;
    if (cap == 0u) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    stfs_meta_ctx_i(ctx)->subject_table.entries =
        (stfs_meta_subject_entry_t *)(void *)(base + STFS_META_SUBJECT_MIRROR_OFFSET);
    stfs_meta_ctx_i(ctx)->subject_table.rows_capacity = cap;
    stfs_meta_ctx_i(ctx)->subject_chain.slots =
        (stfs_meta_subject_slot_t *)(void *)(base + (bytes - ix_bytes));
    stfs_meta_ctx_i(ctx)->subject_chain.slots_capacity =
        ix_bytes / (uint32_t)sizeof(stfs_meta_subject_slot_t);
    return STFS_OK;
}

stfs_status_t stfs_meta_subject_chain_load(stfs_meta_context_t *ctx)
{
    stfs_meta_object_head_t oh;
    const uint8_t *payload = NULL;
    stfs_status_t rc;
    uint32_t s, r;

    /* 任何装载都可能换掉整个行镜像（或中途失败置 count=0）：索引先作废，成功后懒重建。 */
    stfs_meta_subject_index_invalidate(ctx);
    if (ctx->ledger.subject_table_cluster == 0u) {
        return STFS_OK;
    }
    rc = stfs_meta_object_load(ctx, ctx->ledger.subject_table_cluster,
                               ctx->ledger.subject_table_clusters,
                               (uint32_t)STFS_META_OBJ_SUBJECT_TABLE, &oh, &payload);
    if (rc != STFS_OK) {
        return rc;
    }
    if (oh.owner_a != (uint32_t)STFS_META_SUBJECT_ROLE_ROOT) {
        /*
         * REV:2026-12-02-3 这里原来是「v1 兼容读：整表一个对象」那条分支。
         * **已撤**（人类 2026-12-02 裁定：V1 兼容允许撤，全世界没有 V1 的盘存重要数据）。
         * 本格式的主体表**只有**"根索引 + 分片"这一种形态 ⇒ 角色不是 ROOT 的对象就是
         * **非本格式的字节**：判 CORRUPT，如实拒收，不再猜"它可能是旧整表"。
         */
        STFS_RET_CORRUPT();
    }
    {
        const stfs_meta_subject_root_t *rh =
            (const stfs_meta_subject_root_t *)(const void *)payload;
        uint32_t slots_full;
        uint32_t sc;
        uint32_t total_rows;

        if (oh.payload_len < (uint32_t)offsetof(stfs_meta_subject_root_t, shard)) {
            STFS_RET_CORRUPT();
        }
        if (rh->head.magic != STFS_META_TABLE_MAGIC ||
            rh->head.struct_size != (uint32_t)sizeof(stfs_meta_table_head_t) ||
            rh->head.version != STFS_META_FORMAT_VERSION ||
            rh->head.kind != (uint32_t)STFS_META_OBJ_SUBJECT_TABLE ||
            rh->head.reserved0 != 0u ||
            /* B7：`reserved0` 承载回收记录的簇数（0 = 无记录）：无首簇时必须为 0，
             * 有首簇时必须有界（≤ 单对象簇数上限）。 */
            (rh->head.next_id == 0u ? rh->reserved0 != 0u
                                    : rh->reserved0 > STFS_META_OBJECT_MAX_CLUSTERS)) {
            STFS_RET_CORRUPT();
        }
        slots_full = (oh.cluster_count * ctx->payload_bytes -
                      (uint32_t)offsetof(stfs_meta_subject_root_t, shard)) /
                     (uint32_t)sizeof(stfs_cluster_t);
        if (rh->head.capacity != slots_full ||
            rh->head.count > slots_full ||
            oh.payload_len != subj_root_payload_len(rh->head.count)) {
            STFS_RET_CORRUPT(); /* 容量/长度与几何不符：拒不按"能读多少算多少" */
        }
        r = stfs_meta_subject_rows_per_shard(ctx);
        sc = stfs_meta_subject_shard_count_of(ctx, rh->total_rows);
        if (sc != rh->head.count) {
            STFS_RET_CORRUPT(); /* 计数与链长不符 ⇒ 分类错误码 */
        }
        if (rh->total_rows > stfs_meta_ctx_i(ctx)->subject_table.rows_capacity ||
            sc > stfs_meta_ctx_i(ctx)->subject_chain.slots_capacity) {
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        /*
         * `rh` 指向 `obj_scratch`（`stfs_meta_object_load` 的读缓冲）；下面分片循环里
         * 每次 `stfs_meta_object_load` 都会**覆盖同一块 obj_scratch** ⇒ `rh->shard[]` 与
         * `rh->total_rows` 会读到被分片载荷冲掉的内容。因此这里在进入循环前把根索引的
         * 标量/指针**全部拷到局部变量**，循环内绝不回读 `rh`。
         */
        total_rows = rh->total_rows;
        stfs_meta_ctx_i(ctx)->subject_table.head = rh->head;
        stfs_meta_ctx_i(ctx)->subject_table.head.capacity = stfs_meta_ctx_i(ctx)->subject_table.rows_capacity;
        /* B7：回收记录的簇数（根容器自己的 `reserved0`）也要带进内存镜像。 */
        stfs_meta_ctx_i(ctx)->subject_table.reserved0 = rh->reserved0;
        /*
         * 行数**延后**到分片循环成功之后才定稿：循环中途任一失败都会留下
         * "head.count 声称有 total_rows 行、行却未拷全"的半新半旧镜像
         * （读路径据此推导分片/行区间，会读到悬空 obj_cluster ⇒ NOT_FOUND）。
         * 先置 0，成功后再写 total_rows。
         */
        stfs_meta_ctx_i(ctx)->subject_table.head.count = 0u;
        /*
         * 把根索引的全部分片指针**先**拷进 `slots[].cluster`（`rh` 指向 obj_scratch，
         * 下面循环里每次 `stfs_meta_object_load` 都会冲掉同一块 obj_scratch；不先拷出，
         * 从 s≥1 起 `rh->shard[s]` 读到的就是上一个分片的载荷字节）。
         */
        for (s = 0u; s < sc; s++) {
            if (rh->shard[s] == 0u) {
                STFS_RET_CORRUPT(); /* 链指针越界/为 0 ⇒ 分类拒收 */
            }
            stfs_meta_ctx_i(ctx)->subject_chain.slots[s].cluster = rh->shard[s];
        }
        for (s = 0u; s < sc; s++) {
            stfs_meta_object_head_t sh_oh;
            const uint8_t *sh_pl = NULL;
            stfs_meta_table_head_t th;
            uint32_t from = s * r;
            uint32_t cnt = (total_rows - from > r) ? r : (total_rows - from);
            uint32_t shard_cluster = stfs_meta_ctx_i(ctx)->subject_chain.slots[s].cluster;

            rc = stfs_meta_object_load(ctx, shard_cluster, 1u,
                                       (uint32_t)STFS_META_OBJ_SUBJECT_TABLE, &sh_oh,
                                       &sh_pl);
            if (rc != STFS_OK) {
                return rc;
            }
            if (sh_oh.owner_a != (uint32_t)STFS_META_SUBJECT_ROLE_SHARD ||
                sh_oh.owner_b != s) {
                STFS_RET_CORRUPT();
            }
            if (sh_oh.payload_len < (uint32_t)sizeof(th)) {
                STFS_RET_CORRUPT();
            }
            memcpy(&th, sh_pl, sizeof(th));
            rc = stfs_meta_table_head_check(&th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                            STFS_META_SUBJECT_ENTRY_BYTES, r,
                                            sh_oh.payload_len);
            if (rc != STFS_OK) {
                return rc;
            }
            if (th.count != cnt) {
                STFS_RET_CORRUPT(); /* 分片行数与全表行数推导不符 */
            }
            memcpy(stfs_meta_ctx_i(ctx)->subject_table.entries + from,
                   sh_pl + sizeof(stfs_meta_table_head_t),
                   (size_t)cnt * STFS_META_SUBJECT_ENTRY_BYTES);
            /* slots[s].cluster 已在循环前拷好；这里只补内容校验码 */
            stfs_meta_ctx_i(ctx)->subject_chain.slots[s].crc32c = subj_shard_crc(ctx, total_rows, s);
        }
        stfs_meta_ctx_i(ctx)->subject_table.head.count = total_rows; /* 全部分片就位后才定稿 */
        stfs_meta_ctx_i(ctx)->subject_chain.shard_count = sc;
        stfs_meta_ctx_i(ctx)->subject_chain.cluster = ctx->ledger.subject_table_cluster;
        stfs_meta_ctx_i(ctx)->subject_chain.clusters = ctx->ledger.subject_table_clusters;
    }
    /* 装载完成：行镜像整批换了，索引必须保持无效（下一次查找懒建一次完整索引）。 */
    stfs_meta_subject_index_invalidate(ctx);
    /* 装载后的行镜像与盘上分片 CRC 一致 ⇒ 脏分片提示缓存可以从现在开始用。 */
    stfs_meta_ctx_i(ctx)->subj_dirty_n = 0u;
    stfs_meta_ctx_i(ctx)->subj_dirty_flags = STFS_META_SUBJ_DIRTY_F_OK;
    return STFS_OK;
}

stfs_status_t stfs_meta_subject_stage_chain(stfs_meta_context_t *ctx,
                                            stfs_meta_edit_t *edit)
{
    uint32_t total, n, s, i, ndirty = 0u;
    uint32_t dirty[STFS_META_SUBJECT_DIRTY_MAX];
    uint32_t sc_now;
    stfs_meta_edit_object_t *o;

    total = stfs_meta_ctx_i(ctx)->subject_table.head.count;
    n = stfs_meta_subject_shard_count_of(ctx, total);
    sc_now = stfs_meta_ctx_i(ctx)->subject_chain.shard_count;
    if (n > stfs_meta_ctx_i(ctx)->subject_chain.slots_capacity) {
        return STFS_ERR_NO_SPACE; /* 索引内存不够（调用方内存 = 裁定的 ②） */
    }
    {
        const uint32_t flags = stfs_meta_ctx_i(ctx)->subj_dirty_flags;

        if ((flags & STFS_META_SUBJ_DIRTY_F_OK) != 0u &&
            (flags & STFS_META_SUBJ_DIRTY_F_OVERFLOW) == 0u) {
            /* Phase2c：只校验被改动行命中过的分片（旧实现每次提交对全部分片重算 CRC）。 */
            uint32_t di, h;

            for (di = 0u; di < stfs_meta_ctx_i(ctx)->subj_dirty_n; di++) {
                s = (uint32_t)stfs_meta_ctx_i(ctx)->subj_dirty[di];
                if (s >= n) { continue; }
                h = subj_shard_crc(ctx, total, s);
                if (stfs_meta_ctx_i(ctx)->subject_chain.slots[s].cluster == 0u ||
                    stfs_meta_ctx_i(ctx)->subject_chain.slots[s].crc32c != h) {
                    if (ndirty >= STFS_META_SUBJECT_DIRTY_MAX) {
                        return STFS_ERR_TXN_TOO_LARGE;
                    }
                    dirty[ndirty] = s;
                    ndirty += 1u;
                }
            }
            /* 安全网：尚未落盘的新分片（cluster==0）无论提示与否都必须写（行新增必有提示，
             * 这里兜住分片数增长/重载边界，循环仅 O(分片数) 不碰行字节）。 */
            for (s = 0u; s < n; s++) {
                uint32_t dj;

                if (stfs_meta_ctx_i(ctx)->subject_chain.slots[s].cluster != 0u) { continue; }
                for (dj = 0u; dj < ndirty; dj++) {
                    if (dirty[dj] == s) { break; }
                }
                if (dj != ndirty) { continue; }
                if (ndirty >= STFS_META_SUBJECT_DIRTY_MAX) {
                    return STFS_ERR_TXN_TOO_LARGE;
                }
                dirty[ndirty] = s;
                ndirty += 1u;
            }
        } else {
            /* 无提示缓存（首次提交/重载回滚后/提示溢出）：退回全表 CRC 校验一次。 */
            for (s = 0u; s < n; s++) {
                uint32_t crc = subj_shard_crc(ctx, total, s);

                if (stfs_meta_ctx_i(ctx)->subject_chain.slots[s].cluster == 0u ||
                    stfs_meta_ctx_i(ctx)->subject_chain.slots[s].crc32c != crc) {
                    if (ndirty >= STFS_META_SUBJECT_DIRTY_MAX) {
                        return STFS_ERR_TXN_TOO_LARGE; /* 不静默丢行：一次提交的脏片有上界 */
                    }
                    dirty[ndirty] = s;
                    ndirty += 1u;
                }
            }
        }
    }
    if (ndirty == 0u && stfs_meta_ctx_i(ctx)->subject_chain.cluster != 0u && n == sc_now) {
        stfs_meta_ctx_i(ctx)->subj_dirty_n = 0u;
        stfs_meta_ctx_i(ctx)->subj_dirty_flags = STFS_META_SUBJ_DIRTY_F_OK;
        return STFS_OK; /* 表内容未变（仍由既有根索引指向）⇒ 不白写 */
    }
    if (edit->object_count + ndirty + 1u > STFS_META_EDIT_MAX_OBJECTS) {
        return STFS_ERR_TXN_TOO_LARGE;
    }
    /* 根索引对象：`ledger_field = SUBJECT` ⇒ 提交点换的就是它。旧根由 reclaim 的死区
     * 机制归还（`head.next_id`），故这里**不**设 old_cluster（避免二次归还）。 */
    {
        uint32_t plen = subj_root_payload_len(n);

        o = &edit->objects[edit->object_count];
        memset(o, 0, sizeof(*o));
        o->content = subj_root_content(ctx);
        o->content_bytes = STFS_META_OBJECT_MAX_CLUSTERS * ctx->payload_bytes;
        o->mirror = (uint32_t)STFS_META_MIRROR_SUBJECT_ROOT;
        o->ledger_field = (uint32_t)STFS_META_LFIELD_SUBJECT;
        o->subject_mode = (uint32_t)STFS_META_SUBJ_NONE;
        o->subject_index = -1;
        o->desc.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
        o->desc.id = 1u;
        o->desc.gen = (stfs_meta_ctx_i(ctx)->subject_table.head.epoch == 0u) ? 1u
                                                            : stfs_meta_ctx_i(ctx)->subject_table.head.epoch;
        o->desc.epoch = stfs_meta_ctx_i(ctx)->subject_table.head.epoch;
        o->desc.owner_a = (uint32_t)STFS_META_SUBJECT_ROLE_ROOT;
        o->desc.owner_b = 0u;
        o->clusters = subj_object_clusters(plen, ctx->payload_bytes);
        if (o->clusters == 0u || o->clusters > STFS_META_OBJECT_MAX_CLUSTERS ||
            o->clusters > (uint32_t)(STFS_META_OBJECT_MAX_CLUSTERS -
                                     (STFS_META_SUBJECT_DIRTY_MAX + 1u))) {
            return STFS_ERR_BUFFER_TOO_SMALL; /* 根索引放不下 ⇒ 如实拒绝 */
        }
        edit->object_count += 1u;
    }
    for (i = 0u; i < ndirty; i++) {
        s = dirty[i];
        o = &edit->objects[edit->object_count];
        memset(o, 0, sizeof(*o));
        o->content = subj_shard_content(ctx, i);
        o->content_bytes = ctx->payload_bytes;
        o->mirror = (uint32_t)STFS_META_MIRROR_SUBJECT_SHARD;
        o->ledger_field = (uint32_t)STFS_META_LFIELD_NONE;
        o->subject_mode = (uint32_t)STFS_META_SUBJ_NONE;
        o->subject_index = -1;
        o->desc.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
        o->desc.id = 1u;
        o->desc.gen = (stfs_meta_ctx_i(ctx)->subject_table.head.epoch == 0u) ? 1u
                                                            : stfs_meta_ctx_i(ctx)->subject_table.head.epoch;
        o->desc.epoch = stfs_meta_ctx_i(ctx)->subject_table.head.epoch;
        o->desc.owner_a = (uint32_t)STFS_META_SUBJECT_ROLE_SHARD;
        o->desc.owner_b = s;
        o->clusters = 1u;
        o->old_cluster = stfs_meta_ctx_i(ctx)->subject_chain.slots[s].cluster;
        o->old_clusters = (o->old_cluster != 0u) ? 1u : 0u;
        edit->object_count += 1u;
    }
    /*
     * 这里**只排对象、不物化载荷**。物化必须推迟到"换指针之后"
     * （`stfs_meta_subject_rematerialize`，由 cow.c 在 A3 之后调用）：
     * 分片行里的 `obj_cluster` 要等 `edit_swap_subject_pointers` 换新后才正确，
     * 提前物化会把 `obj_cluster == 0`（新建主体）或旧首簇（换版）固化到盘上，
     * 重挂载读回即 `NOT_FOUND`。参见 t13-rootcause.md §二。
     */
    return STFS_OK;
}

/**
 * 在"主体 → 对象指针换新"**之后**，把每个脏分片的内容（含已换新的
 * `obj_cluster`）物化到其对象内容缓冲（载荷在 `content + 72` 处）。
 *
 * 不变量：分片载荷必须由"换指针后"的镜像生成，与根索引（阶段 B 用同一份
 * `slots[].cluster`）对齐。此函数只被 `cow.c` 在 A3 之后、阶段 B 之前调用。
 */
stfs_status_t stfs_meta_subject_rematerialize(stfs_meta_context_t *ctx,
                                              const stfs_meta_edit_t *edit)
{
    uint32_t i;
    uint32_t n = stfs_meta_subject_shard_count_of(ctx, stfs_meta_ctx_i(ctx)->subject_table.head.count);

    for (i = 0u; i < edit->object_count; i++) {
        const stfs_meta_edit_object_t *o = &edit->objects[i];
        uint32_t s;

        if (o->mirror != (uint32_t)STFS_META_MIRROR_SUBJECT_SHARD) {
            continue;
        }
        s = o->desc.owner_b;
        if (s >= n) {
            STFS_RET_CORRUPT(); /* 分片号越界：拒不物化半张表 */
        }
        (void)subj_materialize_shard(ctx, s, o->content);
    }
    return STFS_OK;
}

void stfs_meta_subject_chain_commit(stfs_meta_context_t *ctx,
                                    const stfs_meta_edit_t *edit)
{
    uint32_t i;

    for (i = 0u; i < edit->object_count; i++) {
        const stfs_meta_edit_object_t *o = &edit->objects[i];
        uint32_t s;

        if (o->mirror != (uint32_t)STFS_META_MIRROR_SUBJECT_SHARD) {
            continue;
        }
        s = o->desc.owner_b;
        if (s >= stfs_meta_ctx_i(ctx)->subject_chain.slots_capacity) {
            continue;
        }
        stfs_meta_ctx_i(ctx)->subject_chain.slots[s].cluster = o->new_cluster;
        stfs_meta_ctx_i(ctx)->subject_chain.slots[s].crc32c =
            subj_shard_crc(ctx, stfs_meta_ctx_i(ctx)->subject_table.head.count, s);
    }
    stfs_meta_ctx_i(ctx)->subject_chain.shard_count =
        stfs_meta_subject_shard_count_of(ctx, stfs_meta_ctx_i(ctx)->subject_table.head.count);
    if (edit->ledger.subject_table_cluster != 0u) {
        stfs_meta_ctx_i(ctx)->subject_chain.cluster = edit->ledger.subject_table_cluster;
        stfs_meta_ctx_i(ctx)->subject_chain.clusters = edit->ledger.subject_table_clusters;
    }
    if (edit->write_subject_table != 0u || edit->bump_volume != 0u) {
        /* 本笔提交成功：行镜像与盘上分片一致 ⇒ 清掉提示并保持缓存可用。 */
        stfs_meta_ctx_i(ctx)->subj_dirty_n = 0u;
        stfs_meta_ctx_i(ctx)->subj_dirty_flags = STFS_META_SUBJ_DIRTY_F_OK;
    }
}

/* ==========================================================================
 * 2. 查询
 * ========================================================================== */

stfs_status_t stfs_meta_subject_query(stfs_handle_t volume,
                                      const stfs_subject_t *subject,
                                      stfs_subject_query_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t index;
    stfs_status_t rc;
    const stfs_meta_subject_entry_t *e;
    uint64_t total, done;

    if (ctx == NULL || subject == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    if (subject->kind == (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD) {
        /*
         * 分片主体**委派**给包 30（它是位图的权威）。
         * 这正是"分片 = 责任主体"的落法：一片变更只动该片世代号，
         * 本层不另存一份，因而不会与位图的实际状态不一致。
         */
        stfs_subject_t shard;

        memset(&shard, 0, sizeof(shard));
        rc = stfs_st_shard_subject(ctx->storage_handle, (uint32_t)subject->a, &shard);
        if (rc != STFS_OK) {
            return rc;
        }
        out->subject = shard;
        out->state = (uint32_t)STFS_SUBJECT_STATE_ACTIVE;
        out->authority = (uint32_t)STFS_AUTHORITY_LOCAL;
        /* 位图需重扫时它**不可信**：如实回报"尚未完成"，不假装 100%。 */
        out->progress = (ctx->storage.bitmap_needs_rescan != 0u) ? 0u : 10000u;
        out->crossed_half = (out->progress >= 5000u) ? 1u : 0u;
        out->handed_over = (ctx->storage.bitmap_needs_rescan == 0u) ? 1u : 0u;
        return STFS_OK;
    }

    rc = stfs_meta_subject_index(ctx, subject, &index);
    if (rc != STFS_OK) {
        return rc; /* SUBJECT_UNKNOWN：调用方据此丢弃缓存条目 */
    }
    e = &stfs_meta_ctx_i(ctx)->subject_table.entries[index];
    out->subject = e->subject;
    out->state = e->state;
    switch (e->state) {
    case (uint32_t)STFS_SUBJECT_STATE_FROZEN:
    case (uint32_t)STFS_SUBJECT_STATE_CONVERTING:
        /* 移交进行中（窗口内）：**仍为源侧**（权威不对称）。 */
        out->authority = (uint32_t)STFS_AUTHORITY_HANDOVER_PENDING;
        break;
    default:
        out->authority = (uint32_t)STFS_AUTHORITY_LOCAL;
        break;
    }
    total = e->obj_clusters;
    done = (e->cursor < total) ? e->cursor : total;
    if (total == 0u) {
        out->progress = 10000u;
    } else {
        out->progress = (uint32_t)((done * (uint64_t)STFS_META_PERMYRIAD_BASE) / total);
    }
    /* 越半数是**资格**，不是执行时机；执行发生在窗口边界（handover）。 */
    out->crossed_half = (out->progress >= 5000u) ? 1u : 0u;
    out->handed_over = e->handed_over;
    return STFS_OK;
}

/* ==========================================================================
 * 3. 冻结
 * ========================================================================== */

stfs_status_t stfs_meta_subject_freeze(stfs_handle_t volume,
                                       const stfs_subject_t *subject,
                                       const stfs_subject_t *target)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_subject_entry_t saved;
    stfs_meta_subject_entry_t *e;
    stfs_meta_edit_t edit;
    stfs_meta_commit_result_t cres;
    uint32_t index;
    stfs_status_t rc;

    if (ctx == NULL || subject == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (target != NULL && target->kind != subject->kind) {
        return STFS_ERR_INVALID_ARG; /* 目标身份必须同族，否则不是"转换"而是"搬家" */
    }
    rc = stfs_meta_subject_index(ctx, subject, &index);
    if (rc != STFS_OK) {
        return rc;
    }
    e = &stfs_meta_ctx_i(ctx)->subject_table.entries[index];
    if (e->state != (uint32_t)STFS_SUBJECT_STATE_ACTIVE) {
        return STFS_ERR_ALREADY_EXISTS; /* 已在冻结/转换/丢弃途中 */
    }
    saved = *e;
    e->state = (uint32_t)STFS_SUBJECT_STATE_FROZEN;
    memset(&e->next, 0, sizeof(e->next));
    if (target != NULL) {
        e->next = *target;
    }
    e->cursor = 0u;
    e->dst_cluster = 0u;
    e->dst_clusters = 0u;
    stfs_meta_subject_dirty_note(ctx, index);   /* Phase2c：行已改 ⇒ 标脏其分片 */

    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit.ledger);
    /*
     * 冻结**不递增任何世代**：主体内容没有发生权威性变更（§6）。
     * 世代号只在转换完成时递增**目标**主体。
     */
    rc = stfs_meta_subject_table_stage(ctx, &edit);
    if (rc == STFS_OK) {
        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        rc = stfs_meta_edit_commit(ctx, &edit, &cres);
    }
    if (rc != STFS_OK) {
        *e = saved; /* 镜像回滚：崩溃前不能留下"半新半旧"的内存状态 */
    }
    return rc;
}

/* ==========================================================================
 * 4. 预算制增量转换
 * ========================================================================== */

/**
 * 转换完成时的簿记（在同一个改动集里原子完成）。
 *
 * | 情形 | 目标主体 | 源主体 |
 * | :--- | :--- | :--- |
 * | `next` 有效 | 认领目标对象 + **世代 +1**（移交完成时递增） | 置 DEAD（整体丢弃） |
 * | `next` 为 0 | 无（没有可移交的身份） | 置 DEAD |
 */
static stfs_status_t subj_convert_finish(stfs_meta_context_t *ctx,
                                         stfs_meta_edit_t *edit,
                                         stfs_meta_subject_entry_t *src,
                                         uint32_t src_index,
                                         uint32_t map_id)
{
    stfs_meta_edit_object_t *o;
    uint32_t next_valid = (src->next.gen != 0u || src->next.a != 0u ||
                           src->next.b != 0u)
                              ? 1u
                              : 0u;
    stfs_status_t rc;

    if (next_valid != 0u) {
        if (edit->object_count >= STFS_META_STAGE_SLOTS) {
            return STFS_ERR_TXN_TOO_LARGE;
        }
        o = &edit->objects[edit->object_count];
        memset(o, 0, sizeof(*o));
        o->subject = src->next;
        o->subject_mode = (uint32_t)STFS_META_SUBJ_EXISTING;
        o->subject_index = -1;
        o->clusters = 0u;
        o->adopt_cluster = src->dst_cluster;
        o->adopt_clusters = src->dst_clusters;
        edit->object_count += 1u;
        /*
         * "已实际移交"记在**目标**身上：资格（越半数）与执行（完成）必须能
         * 分开回答（§6 移交裁定）。源侧只置 DEAD，不递增自己的世代。
         * 目标可能尚未登记，故经改动集传递、在应用阶段打标记。
         */
        edit->pending_handover = 1u;
        edit->pending_handover_target = src->next;
    }
    /* 源主体丢弃：不再接受任何写入，缓存按映射丢弃（不能"转换到一半还留着"）。 */
    src->state = (uint32_t)STFS_SUBJECT_STATE_DEAD;
    stfs_meta_subject_dead_notify(ctx, src_index);
    src->obj_cluster = 0u;
    src->obj_clusters = 0u;
    src->dst_cluster = 0u;
    src->dst_clusters = 0u;
    src->cursor = 0u;
    stfs_meta_subject_dirty_note(ctx, src_index);
    (void)map_id;
    rc = stfs_meta_subject_table_stage(ctx, edit);
    return rc;
}

stfs_status_t stfs_meta_subject_convert(stfs_handle_t volume,
                                        const stfs_subject_t *subject,
                                        uint64_t budget_clusters,
                                        stfs_meta_subject_convert_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_subject_entry_t saved, *e;
    stfs_meta_edit_t edit;
    stfs_meta_commit_result_t cres;
    uint32_t index, steps, i;
    stfs_status_t rc;

    if (ctx == NULL || subject == NULL || out == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_subject_index(ctx, subject, &index);
    if (rc != STFS_OK) {
        return rc;
    }
    e = &stfs_meta_ctx_i(ctx)->subject_table.entries[index];
    if (e->state != (uint32_t)STFS_SUBJECT_STATE_FROZEN &&
        e->state != (uint32_t)STFS_SUBJECT_STATE_CONVERTING) {
        return STFS_ERR_SUBJECT_UNKNOWN; /* 未冻结：没有可转换的对象 */
    }
    saved = *e;
    out->total_clusters = e->obj_clusters;
    out->map.struct_size = (uint32_t)sizeof(out->map);
    out->map.old_subject = e->subject;
    out->map.next_subject = e->next;
    out->map.state = (uint32_t)STFS_SUBJECT_STATE_CONVERTING;

    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit.ledger);

    /* 第一次推进前先分配目标区间（连续簇；分配归包 70，本层只提要求）。 */
    if (e->dst_cluster == 0u && e->obj_clusters != 0u) {
        rc = stfs_meta_alloc_clusters(ctx, e->obj_clusters,
                                      (uint32_t)STFS_ST_PURPOSE_NORMAL, &e->dst_cluster);
        if (rc != STFS_OK) {
            *e = saved;
            return rc;
        }
        e->dst_clusters = e->obj_clusters;
        stfs_meta_ctx_i(ctx)->stats.clusters_allocated += e->obj_clusters;
    }
    e->state = (uint32_t)STFS_SUBJECT_STATE_CONVERTING;
    stfs_meta_subject_dirty_note(ctx, index);

    steps = (budget_clusters > (uint64_t)e->obj_clusters)
                ? e->obj_clusters
                : (uint32_t)budget_clusters;
    if (steps > e->obj_clusters - (uint32_t)e->cursor) {
        steps = e->obj_clusters - (uint32_t)e->cursor;
    }
    /*
     * 起点只取一次：若在循环里读 `e->cursor`，它会被本循环递增，
     * 于是"一次做完"与"分几次做完"就会写到不同位置（自查中实测到过这个缺陷，
     * AC-40.7 的等价性断言正是为它准备的）。
     */
    {
        uint64_t pos = e->cursor;

        for (i = 0; i < steps; i++) {
            stfs_cluster_t src_cluster =
                (stfs_cluster_t)(e->obj_cluster + pos + (uint64_t)i);
            stfs_cluster_t dst_cluster =
                (stfs_cluster_t)(e->dst_cluster + pos + (uint64_t)i);
            stfs_st_io_result_t io;

            memset(&io, 0, sizeof(io));
            io.struct_size = (uint32_t)sizeof(io);
            /* 逐簇搬：读旧版本（CoW 下旧簇始终有效）→ 写新位置。 */
            rc = stfs_st_cluster_read(ctx->storage_handle, src_cluster, ctx->obj_scratch,
                                      ctx->payload_bytes, (uint32_t)STFS_VERIFY_CRC32C,
                                      &io);
            if (rc != STFS_OK) {
                *e = saved;
                return rc;
            }
            if (pos + (uint64_t)i == 0u) {
                /* 首簇：改对象头里的身份与代次（长度不变，故逐簇搬得动）。 */
                stfs_meta_object_head_t head;

                memcpy(&head, ctx->obj_scratch, sizeof(head));
                if (head.magic != STFS_META_OBJECT_MAGIC) {
                    *e = saved;
                    STFS_RET_CORRUPT();
                }
                head.gen = (e->next.gen != 0u) ? (e->next.gen + 1u)
                                               : (head.gen + 1u);
                head.epoch += 1u;
                head.owner_a = (uint32_t)e->next.a;
                head.owner_b = (uint32_t)e->next.b;
                head.crc32c = stfs_sp_crc32c((const uint8_t *)&head,
                                             offsetof(stfs_meta_object_head_t, crc32c));
                memcpy(ctx->obj_scratch, &head, sizeof(head));
            }
            rc = stfs_st_cluster_write(ctx->storage_handle, dst_cluster, ctx->obj_scratch,
                                       ctx->payload_bytes,
                                       (uint32_t)STFS_ST_PURPOSE_NORMAL, &io);
            if (rc != STFS_OK) {
                *e = saved; /* 目标簇未被任何指针引用：中断即"没发生过" */
                return rc;
            }
            out->converted_clusters += 1u;
        }
        e->cursor = pos + (uint64_t)steps;
        stfs_meta_subject_dirty_note(ctx, index);
    }

    out->cursor = e->cursor;
    out->deferred_clusters = (e->obj_clusters > e->cursor)
                                 ? (e->obj_clusters - (uint32_t)e->cursor)
                                 : 0u;
    if (e->obj_clusters == 0u || e->cursor >= e->obj_clusters) {
        /* 完成：目标世代递增 + 源主体丢弃（同一改动集内原子完成）。 */
        stfs_gen_t next_gen = 0;
        uint32_t next_valid = (e->next.gen != 0u || e->next.a != 0u ||
                               e->next.b != 0u)
                                  ? 1u
                                  : 0u;

        if (next_valid != 0u) {
            stfs_subject_t probe = e->next;
            uint32_t tindex;

            if (stfs_meta_subject_index(ctx, &probe, &tindex) == STFS_OK) {
                next_gen = stfs_meta_ctx_i(ctx)->subject_table.entries[tindex].subject.gen;
            }
        }
        rc = subj_convert_finish(ctx, &edit, e, index, 0u);
        if (rc != STFS_OK) {
            *e = saved;
            return rc;
        }
        out->done = 1u;
        out->discarded = (e->next.gen == 0u && e->next.a == 0u && e->next.b == 0u)
                             ? 1u
                             : 0u;
        out->map.state = (out->discarded != 0u) ? (uint32_t)STFS_SUBJECT_STATE_DEAD
                                                : (uint32_t)STFS_SUBJECT_STATE_ACTIVE;
        out->map.next_subject.gen = (next_gen == 0u) ? 0u : (next_gen + 1u);
        out->map.cursor = 0u;
    } else {
        rc = stfs_meta_subject_table_stage(ctx, &edit);
        if (rc != STFS_OK) {
            *e = saved;
            return rc;
        }
        out->map.cursor = e->cursor;
    }

    memset(&cres, 0, sizeof(cres));
    cres.struct_size = (uint32_t)sizeof(cres);
    rc = stfs_meta_edit_commit(ctx, &edit, &cres);
    if (rc != STFS_OK) {
        *e = saved; /* 提交失败：内存游标回滚（盘上仍是旧游标，二者一致） */
        return rc;
    }
    if (out->done != 0u) {
        /* 源对象的目标区间已认领给新身份：旧版本簇按引用情况回收。 */
        if (saved.obj_clusters != 0u && saved.obj_cluster != 0u) {
            if (stfs_meta_refcount_enabled(ctx) != 0u) {
                uint32_t refs = 1u;

                if (stfs_meta_refcount_release_edge(ctx, saved.obj_cluster, saved.obj_clusters,
                                                    &refs) != STFS_OK) {
                    stfs_meta_ctx_i(ctx)->stats.orphan_clusters += saved.obj_clusters;
                } else if (refs == 0u) {
                    if (stfs_meta_object_free(ctx, saved.obj_cluster, saved.obj_clusters) == STFS_OK) {
                        (void)stfs_meta_refc_reap(&stfs_meta_ctx_i(ctx)->refcount,
                                                  saved.obj_cluster, saved.obj_clusters);
                    } else {
                        stfs_meta_ctx_i(ctx)->stats.orphan_clusters += saved.obj_clusters;
                    }
                }
                out->map.cursor = 0u;
            } else if (stfs_meta_has_snapshots(ctx) != 0u) {
                stfs_meta_ctx_i(ctx)->stats.orphan_clusters += saved.obj_clusters;
                out->map.cursor = 0u;
            } else if (stfs_meta_object_free(ctx, saved.obj_cluster,
                                             saved.obj_clusters) == STFS_OK) {
                /* 已回收 */
            }
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_subject_gen_map(stfs_handle_t volume, stfs_seq_t since_seq,
                                        stfs_subject_map_t *maps, uint32_t *count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t i, written = 0u, need = 0u;

    if (ctx == NULL || count == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    /*
     * `since_seq` 在本版**只用于调用方判断陈旧性**，不做过滤：失效通知本身
     * 幂等、可丢失、可乱序、可重放（10-公共约定 §6），多发一遍没有副作用；
     * 少发才会造成永久陈旧。故这里总是返回全部可转换映射。
     */
    (void)since_seq;
    for (i = 0; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
        const stfs_meta_subject_entry_t *e = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

        if (e->state == (uint32_t)STFS_SUBJECT_STATE_ACTIVE && e->next.gen == 0u &&
            e->next.a == 0u && e->next.b == 0u) {
            continue; /* 从未参与转换：没有映射可报 */
        }
        need += 1u;
        if (maps != NULL && written < *count) {
            stfs_subject_map_t *m = &maps[written];

            memset(m, 0, sizeof(*m));
            m->struct_size = (uint32_t)sizeof(*m);
            m->old_subject = e->subject;
            m->next_subject = e->next;
            m->state = e->state;
            m->cursor = e->cursor;
            written += 1u;
        }
    }
    if (maps == NULL || *count < need) {
        *count = need;
        return (maps == NULL) ? STFS_OK : STFS_ERR_BUFFER_TOO_SMALL;
    }
    *count = written;
    return STFS_OK;
}

stfs_status_t stfs_meta_subject_handover(stfs_handle_t volume,
                                         const stfs_subject_t *subject,
                                         const stfs_subject_t *target,
                                         stfs_meta_handover_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t index;
    stfs_status_t rc;

    if (ctx == NULL || subject == NULL || out == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    if (target != NULL && target->kind != subject->kind) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_subject_index(ctx, subject, &index);
    if (rc != STFS_OK) {
        return rc;
    }
    if (stfs_meta_ctx_i(ctx)->subject_table.entries[index].state ==
            (uint32_t)STFS_SUBJECT_STATE_ACTIVE) {
        /*
         * **空窗口完全无操作**：不递增任何世代、不产生任何失效。
         * 否则每个窗口边界都会造成一次无意义的缓存失效风暴（§6 移交裁定）。
         * 因此这里直接返回，连总账都不写。
         */
        out->empty_window = 1u;
        out->handed_over_count = 0u;
        out->mutated_count = 0u;
        return STFS_OK;
    }
    {
        stfs_meta_subject_convert_result_t cres;
        uint64_t guard;

        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        /* 窗口边界执行：本次窗口内的预算 = 该主体全部剩余簇（一次做完）。 */
        for (guard = 0u; guard <= (uint64_t)stfs_meta_ctx_i(ctx)->subject_table.entries[index].obj_clusters;
             guard++) {
            rc = stfs_meta_subject_convert(volume, subject, UINT64_C(0xFFFFFFFF), &cres);
            if (rc != STFS_OK) {
                return rc;
            }
            if (cres.done != 0u) {
                break;
            }
            if (cres.deferred_clusters == 0u) {
                break;
            }
        }
        out->handed_over_count = (cres.done != 0u) ? 1u : 0u;
        out->mutated_count = (cres.done != 0u && cres.discarded == 0u) ? 1u : 0u;
        if (out->mutated_count != 0u) {
            out->mutated[0] = cres.map.next_subject;
        }
    }
    return STFS_OK;
}

/* ==========================================================================
 * 4b. 窗口主体集（「本窗口该含哪些主体」——集合归 40，50 只执行）
 *
 * 口径见 `meta.h` 的 `stfs_meta_subject_window_set` 注释：待移交（state ∈ {FROZEN,
 * CONVERTING}、handed_over == 0；进度过半只是资格计数，不是闸门）。这里**只读**主体表镜像，
 * 不动盘、不改游标、不递增任何世代——选主体不是执行移交，执行在 50 的窗口边界。
 * ========================================================================== */

/* 入选条件 = 待移交（FROZEN / CONVERTING 且未移交过）。
 * 为什么不拿进度过半当闸门：进度过半是**资格计数**（`subject_query.crossed_half`），
 * 不是执行闸门——50 的 `handover` 只按 state 判（ACTIVE 才算空窗口），并在窗口边界
 * 以一次性预算把剩余簇转换完。而 40 今天没有对外的增量转换入口，若在这里要求
 * 进度过半，真实路径上集合永远是空的（窗口永远只开空窗口）。 */
static uint32_t subj_window_entry_eligible(const stfs_meta_subject_entry_t *e)
{
    if (e->state != (uint32_t)STFS_SUBJECT_STATE_FROZEN &&
        e->state != (uint32_t)STFS_SUBJECT_STATE_CONVERTING) {
        return 0u; /* ACTIVE = 无待办；DEAD = 已丢弃 */
    }
    if (e->handed_over != 0u) {
        return 0u; /* 已实际移交：50 的 commit 对它是跳过（同口径） */
    }
    return 1u;
}

stfs_status_t stfs_meta_subject_window_set(stfs_handle_t volume,
                                           stfs_subject_t *subjects,
                                           stfs_subject_t *targets,
                                           uint32_t cap, uint32_t *count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t i, need = 0u, written = 0u;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (count == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *count = 0u;
    if (cap != 0u && (subjects == NULL || targets == NULL)) {
        return STFS_ERR_INVALID_ARG; /* 要写数组却半缺：不猜、不写半份 */
    }
    for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
        if (subj_window_entry_eligible(
                &stfs_meta_ctx_i(ctx)->subject_table.entries[i]) != 0u) {
            need += 1u;
        }
    }
    if (cap == 0u) {
        *count = need;
        return STFS_OK; /* 只问条数：零写 */
    }
    if (need > cap || need > STFS_META_WINDOW_SET_MAX) {
        *count = need;
        return STFS_ERR_BUFFER_TOO_SMALL; /* 真实条数照报，不截断、不写半份 */
    }
    for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count && written < need; i++) {
        const stfs_meta_subject_entry_t *e =
            &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

        if (subj_window_entry_eligible(e) == 0u) {
            continue;
        }
        subjects[written] = e->subject;
        targets[written] = e->next;
        if (e->next.a == 0u && e->next.b == 0u && e->next.gen == 0u) {
            /* next 全 0 = 只能整体丢弃；handover 的同族闸门要求 kind 相同，
             * 给同 kind 的空目标（身份仍取自表内 next，不靠这个出参）。 */
            memset(&targets[written], 0, sizeof(targets[written]));
            targets[written].kind = e->subject.kind;
        }
        written += 1u;
    }
    *count = written;
    return STFS_OK;
}

/* ==========================================================================
 * 5. 读路径：提交的可见版本
 * ========================================================================== */

/* 内部无 guard 实现体（写路径/目录链/对象装载等内部调用）；公共入口包 guard。 */
stfs_status_t stfs_meta_subject_read_core(stfs_handle_t volume,
                                          const stfs_subject_t *subject,
                                          uint8_t *out, uint32_t cap, uint32_t *out_len,
                                          stfs_gen_t *out_gen)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_cluster_t cluster = 0u;
    uint32_t clusters = 0u;
    stfs_gen_t gen = 0u;
    stfs_meta_object_head_t head;
    const uint8_t *payload = NULL;
    stfs_status_t rc;

    if (ctx == NULL || subject == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out_len != NULL) {
        *out_len = 0u;
    }
    rc = stfs_meta_subject_visible_ref(ctx, subject, &cluster, &clusters, &gen);
    if (rc != STFS_OK) {
        return rc;
    }
    if (cluster == 0u || clusters == 0u) {
        return STFS_ERR_NOT_FOUND; /* 主体存在但没有对象 */
    }
    rc = stfs_meta_object_load(ctx, cluster, clusters, 0u, &head, &payload);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_len != NULL) {
        *out_len = head.payload_len;
    }
    if (out_gen != NULL) {
        /* 权威世代在主体表；对象头的 gen 只是自述（供诊断）。 */
        *out_gen = gen;
    }
    if (out == NULL || cap < head.payload_len) {
        if (head.payload_len == 0u) {
            return STFS_OK;
        }
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (head.payload_len != 0u) {
        memcpy(out, payload, head.payload_len);
    }
    return STFS_OK;
}

/* 公共读入口（W1B/P2）：有挂起提交组时先 retire 再服务读。 */
stfs_status_t stfs_meta_subject_read(stfs_handle_t volume,
                                     const stfs_subject_t *subject,
                                     uint8_t *out, uint32_t cap, uint32_t *out_len,
                                     stfs_gen_t *out_gen)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_status_t rrc;

    if (ctx == NULL || subject == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rrc = stfs_meta_read_retire_ctx(ctx);
    if (rrc != STFS_OK) { return rrc; }
    return stfs_meta_subject_read_core(volume, subject, out, cap, out_len, out_gen);
}
