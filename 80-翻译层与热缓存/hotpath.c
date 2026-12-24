/*
 * hotpath.c —— 动作 80（翻译层与热缓存）批 80-C：热路径（命中**直接读块**）
 * ============================================================================
 * 覆盖：`AC-80.1`（热路径命中时直接读块、**不经过用户态模块** ⇒ 打桩计数验证）
 *       `AC-80.2`（热路径命中延迟达**微秒级**，不含寻道 ⇒ 计时）
 *       `AC-80.11`（热路径**不分配** ⇒ 源码/符号表检查，器具见 `test/static_checks.py`）
 *       `AC-80.13`（`bypass_cache` 生效 ⇒ 绕过后读到最新值）
 *
 * 三条设计纪律：
 *   1. **命中时不问用户态**：命中路径**只**调 `block_read`（直读通道）。
 *      `module_locate` 只在"未命中"或"显式 bypass"时被调用 —— 调用计数是可判读证据。
 *   2. **本文件零分配、零全局可变状态**：缓存、世代映射、输出缓冲全部由调用方提供；
 *      因此它同时进 `sources` 与 `uefi_sources`（freestanding 目标下根本没有分配器可用）。
 *   3. **不吞错**：`module_locate` / `block_read` 的负返回**原样透传**；本文件只新增
 *      "未注入 ⇒ `STFS_ERR_NOT_READY`"与入参校验两种自身错误，**不新增错误码**。
 *
 * 缓存里存的是**位置**（本批用不透明 64 位 = 块地址），不是值 ——
 * 因为"命中直接读块"意味着命中时**仍要读一次块**，只是**不问用户态**。
 */

#include "stfs_translate.h"

stfs_status_t stfs_tl_hotpath_init(stfs_tl_hotpath_t *hp,
                                   stfs_tl_cache_t *cache,
                                   stfs_tl_gen_map_t *map,
                                   stfs_tl_block_read_fn block_read, void *block_ctx,
                                   stfs_tl_module_locate_fn module_locate,
                                   void *module_ctx)
{
    if (hp == NULL || cache == NULL || map == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (block_read == NULL || module_locate == NULL) {
        return STFS_ERR_NOT_READY;   /* 两个注入点缺一不可：没有直读通道就不叫热路径 */
    }
    hp->struct_size = (uint32_t)sizeof(stfs_tl_hotpath_t);
    hp->reserved0 = 0u;
    hp->cache = cache;
    hp->map = map;
    hp->block_read = block_read;
    hp->module_locate = module_locate;
    hp->block_ctx = block_ctx;
    hp->module_ctx = module_ctx;
    hp->hits = 0u;
    hp->misses = 0u;
    hp->block_calls = 0u;
    hp->module_calls = 0u;
    hp->bypasses = 0u;
    hp->reserved1 = 0u;
    return STFS_OK;
}

/** 走直读通道读一次块：计数器 +1，并**原样透传**结果。 */
static stfs_status_t tl_hot_block_read(stfs_tl_hotpath_t *hp, uint64_t location,
                                       uint8_t *out, uint32_t out_cap, uint32_t *out_len)
{
    hp->block_calls++;
    return hp->block_read(hp->block_ctx, location, out, out_cap, out_len);
}

/** 走用户态模块问一次位置：计数器 +1，并**原样透传**结果。 */
static stfs_status_t tl_hot_module_locate(stfs_tl_hotpath_t *hp,
                                          const stfs_subject_t *subject,
                                          uint64_t *out_location)
{
    hp->module_calls++;
    return hp->module_locate(hp->module_ctx, subject, out_location);
}

/** 未命中 / bypass 之后：问用户态取位置、按当前世代填缓存、再直读。 */
static stfs_status_t tl_hot_refill_and_read(stfs_tl_hotpath_t *hp,
                                            const stfs_subject_t *subject,
                                            uint8_t *out, uint32_t out_cap,
                                            uint32_t *out_len)
{
    stfs_gen_t    gen = 0u;
    uint64_t      location = 0u;
    stfs_status_t rc;

    rc = tl_hot_module_locate(hp, subject, &location);
    if (rc != STFS_OK) {
        return rc;                   /* 用户态说不行就是不行，不猜、不改写 */
    }
    rc = stfs_tl_gen_map_current(hp->map, subject, &gen);
    if (rc != STFS_OK) {
        /* 无权威世代可依 ⇒ **不填缓存**（宁可每次问用户态，也不塞进不可校验的条目）。 */
        return rc;
    }
    rc = stfs_tl_cache_fill(hp->cache, subject, gen, location);
    if (rc != STFS_OK && rc != STFS_ERR_BUFFER_TOO_SMALL) {
        return rc;
    }
    /* 缓存满了不阻塞本次读取：读路径的正确性不依赖"填得进去"。 */
    return tl_hot_block_read(hp, location, out, out_cap, out_len);
}

stfs_status_t stfs_tl_hot_read(stfs_tl_hotpath_t *hp,
                               const stfs_subject_t *subject,
                               uint32_t bypass_cache,
                               uint8_t *out, uint32_t out_cap, uint32_t *out_len)
{
    uint64_t      location = 0u;
    stfs_status_t rc;

    if (hp == NULL || subject == NULL || out == NULL || out_len == NULL || out_cap == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (hp->block_read == NULL || hp->module_locate == NULL) {
        return STFS_ERR_NOT_READY;
    }

    if (bypass_cache != 0u) {
        /* AC-80.13：**跳过命中判定**，直接取最新位置并刷新缓存。
         * 这条不是"优化开关"，而是"我现在必须看最新值"的语义 —— 因此它**必须**绕开缓存，
         * 而不是"绕开后仍用缓存里的旧位置"。 */
        hp->bypasses++;
        return tl_hot_refill_and_read(hp, subject, out, out_cap, out_len);
    }

    rc = stfs_tl_cache_lookup(hp->cache, hp->map, subject, &location);
    if (rc == STFS_OK) {
        /* ===== 命中路径（AC-80.1）=====
         * 只用直读通道读块：**不调** `module_locate` ⇒ `module_calls` 不增加。
         * 这是本包最关键的一条性能/结构契约（热路径不逐操作 IPC）。 */
        hp->hits++;
        return tl_hot_block_read(hp, location, out, out_cap, out_len);
    }

    /* 未命中：`-40`（无条目）/ `-110`（陈旧，已被就地丢弃）/ `-111`（无权威世代）。
     * 三种都走慢路径重取；其中 `-111` 会在重取时由 `gen_map_current` 再报一次，如实透传。 */
    hp->misses++;
    return tl_hot_refill_and_read(hp, subject, out, out_cap, out_len);
}
