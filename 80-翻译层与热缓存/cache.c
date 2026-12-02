/*
 * cache.c —— 动作 80（翻译层与热缓存）批 80-A：只读元数据缓存 + 世代号校验
 *
 * 覆盖：AC-80.4（世代号不匹配即失效，且**不依赖**收到通知）
 *       AC-80.6（一次变更只失效它触及的主体）
 *
 * 两条纪律（对应开发包《关键设计点 1 / 3》）：
 *   1. 缓存键是**最小责任主体** `(kind, a, b)`，校验是
 *      `entry.gen == 当前世代` 的**版本比较**，不是"匹配通知清单"。
 *      因此漏收通知不会造成永久陈旧，收到重复通知也无副作用。
 *   2. **不得**用卷级 / 全局事务号做逐条目校验
 *      （`valid = (cached_seq == volume.committed_seq)` 是明确的反模式）——
 *      那会把"只失效触及的主体"退化成失效风暴（AC-80.6）。
 *
 * 本文件为纯逻辑层：无动态分配（缓存结构由调用方提供）、无全局可变状态、
 * 无宿主头，可 freestanding 编译。
 */

#include "stfs_translate.h"

/* ---- 内部：条目查找 / 取空槽（缓存的单一实现点） ---- */

static stfs_tl_cache_entry_t *tl_cache_find(stfs_tl_cache_t *cache,
                                            const stfs_subject_t *subject)
{
    uint32_t i;

    for (i = 0u; i < STFS_TL_CACHE_SLOTS; ++i) {
        if ((cache->entries[i].used != 0u) &&
            stfs_tl_subject_same_key(&cache->entries[i].subject, subject)) {
            return &cache->entries[i];
        }
    }
    return NULL;
}

static stfs_tl_cache_entry_t *tl_cache_free(stfs_tl_cache_t *cache)
{
    uint32_t i;

    for (i = 0u; i < STFS_TL_CACHE_SLOTS; ++i) {
        if (cache->entries[i].used == 0u) {
            return &cache->entries[i];
        }
    }
    return NULL;
}

static void tl_cache_clear_entry(stfs_tl_cache_entry_t *entry)
{
    entry->subject.kind = 0u;
    entry->subject.reserved0 = 0u;
    entry->subject.a = 0u;
    entry->subject.b = 0u;
    entry->subject.gen = 0u;
    entry->subject.reserved1 = 0u;
    entry->value = 0u;
    entry->used = 0u;
    entry->reserved0 = 0u;
}

static void tl_cache_drop(stfs_tl_cache_t *cache, stfs_tl_cache_entry_t *entry)
{
    tl_cache_clear_entry(entry);
    cache->count--;
}

/* ---- 公开接口 ---- */

stfs_status_t stfs_tl_cache_init(stfs_tl_cache_t *cache)
{
    uint32_t i;

    if (cache == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < STFS_TL_CACHE_SLOTS; ++i) {
        cache->entries[i].subject.kind = 0u;
        cache->entries[i].subject.reserved0 = 0u;
        cache->entries[i].subject.a = 0u;
        cache->entries[i].subject.b = 0u;
        cache->entries[i].subject.gen = 0u;
        cache->entries[i].subject.reserved1 = 0u;
        cache->entries[i].value = 0u;
        cache->entries[i].used = 0u;
        cache->entries[i].reserved0 = 0u;
    }
    /* 批 80-C：暂存位也必须清零，否则"提交前必 miss"会被上一轮的残留破坏。 */
    tl_cache_clear_entry(&cache->staged);
    cache->staged_used = 0u;
    cache->reserved1 = 0u;
    cache->struct_size = (uint32_t)sizeof(stfs_tl_cache_t);
    cache->count = 0u;
    return STFS_OK;
}

stfs_status_t stfs_tl_cache_fill(stfs_tl_cache_t *cache,
                                 const stfs_subject_t *subject,
                                 stfs_gen_t gen,
                                 uint64_t value)
{
    stfs_tl_cache_entry_t *entry;

    if (cache == NULL || subject == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (!stfs_tl_subject_kind_valid(subject) || gen == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    entry = tl_cache_find(cache, subject);
    if (entry == NULL) {
        entry = tl_cache_free(cache);
        if (entry == NULL) {
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        entry->used = 1u;
        cache->count++;
    }
    entry->subject = *subject;
    entry->subject.gen = gen;   /* 世代快照：校验时的比较基准 */
    entry->value = value;
    return STFS_OK;
}

stfs_status_t stfs_tl_cache_lookup(stfs_tl_cache_t *cache,
                                   const stfs_tl_gen_map_t *map,
                                   const stfs_subject_t *subject,
                                   uint64_t *out_value)
{
    stfs_tl_cache_entry_t *entry;
    stfs_gen_t             current = 0u;
    stfs_status_t          rc;

    if (cache == NULL || map == NULL || subject == NULL || out_value == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    entry = tl_cache_find(cache, subject);
    if (entry == NULL) {
        return STFS_ERR_NOT_FOUND;
    }

    rc = stfs_tl_gen_map_current(map, subject, &current);
    if (rc != STFS_OK) {
        /* 无权威世代可依（映射里没有该主体）⇒ 不得供值，且条目不可信，就地丢弃。 */
        tl_cache_drop(cache, entry);
        return rc;
    }

    if (entry->subject.gen != current) {
        /* 版本比较：不一致即陈旧 ⇒ 丢弃条目并上报"陈旧"（与普通 miss 区分开）。 */
        tl_cache_drop(cache, entry);
        return STFS_ERR_SUBJECT_STALE;
    }

    *out_value = entry->value;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 批 80-C：提交闸门（暂存 → 提交）—— AC-80.3                          */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_tl_cache_stage(stfs_tl_cache_t *cache,
                                  const stfs_subject_t *subject,
                                  stfs_gen_t gen,
                                  uint64_t value)
{
    if (cache == NULL || subject == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (!stfs_tl_subject_kind_valid(subject) || gen == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* **闸门本体**：只写 `staged`。`entries[]` 一个字节都不碰
     * ⇒ `stfs_tl_cache_lookup()` 在提交前**必然** miss（AC-80.3）。 */
    cache->staged.subject = *subject;
    cache->staged.subject.gen = gen;
    cache->staged.value = value;
    cache->staged.used = 1u;
    cache->staged.reserved0 = 0u;
    cache->staged_used = 1u;     /* 再次 stage 覆盖上一次：最后一次暂存有效 */
    return STFS_OK;
}

stfs_status_t stfs_tl_cache_commit(stfs_tl_cache_t *cache)
{
    stfs_status_t rc;

    if (cache == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (cache->staged_used == 0u) {
        return STFS_ERR_NOT_FOUND;   /* 没有可提交的东西：明说，不静默成功 */
    }
    /* 提升走与 `fill` **同一条**插入路径（唯一实现点）⇒ 可见性与世代快照行为完全一致。 */
    rc = stfs_tl_cache_fill(cache, &cache->staged.subject,
                            cache->staged.subject.gen, cache->staged.value);
    if (rc != STFS_OK) {
        return rc;                   /* 槽位不足等 ⇒ 暂存位**保持原样**，可重试或 abort */
    }
    tl_cache_clear_entry(&cache->staged);
    cache->staged_used = 0u;
    return STFS_OK;
}

stfs_status_t stfs_tl_cache_stage_abort(stfs_tl_cache_t *cache)
{
    if (cache == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    tl_cache_clear_entry(&cache->staged);
    cache->staged_used = 0u;
    return STFS_OK;                  /* 幂等：空暂存位上回滚也算成功 */
}
