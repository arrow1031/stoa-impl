/*
 * bind.c —— 包 80（翻译层与热缓存）· 批 E5-补：**卷级缓存实例**（装配面）
 * ============================================================================
 * 对应审计：`verify/T19-生产消费者普查.md:76-84` 把本包 9 条公开入口判为
 * "公开但库内无任何非测试引用"，处置口径是"**接上层（或装配表）**"。
 *
 * 本文件就是那一层"上层要调的东西"：一个卷级实例（缓存 + 世代映射 + 热路径 + ring）
 * 与它的动作。**只做校验与转调**，不新增任何第二份语义：
 *   · bind        → `stfs_tl_cache_init` / `stfs_tl_gen_map_init` /
 *                   `stfs_tl_gen_map_register` / `stfs_tl_hotpath_init`
 *   · read        → `stfs_tl_hot_read`（命中只读块、不问用户态；AC-80.1）
 *   · stage/commit/abort → `stfs_tl_cache_stage` / `_commit` / `_stage_abort`（AC-80.3）
 *   · invalidate  → `stfs_tl_gen_map_current` + `stfs_tl_gen_map_bump`（权威递增，AC-80.4）
 *   · apply_invalidate → `stfs_tl_subject_invalidate`（AC-80.5）
 *   · batch_*     → `stfs_tl_ring_produce_begin` / `_commit` / `_abort`（AC-80.7/.9/.10）
 *
 * 纪律（与全包一致）：无动态分配、无全局可变状态、无宿主头 ⇒ freestanding 可编。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_translate.h"

/* ------------------------------------------------------------------ */
/* 装配                                                                */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_tl_volume_bind(stfs_tl_volume_t *vol, uint32_t vol_bytes,
                                  const stfs_subject_t *volume_subject,
                                  stfs_tl_block_read_fn block_read, void *block_ctx,
                                  stfs_tl_module_locate_fn module_locate, void *module_ctx)
{
    stfs_status_t rc;
    uint32_t i;

    /* ① 尺寸闸门**必须在任何一次访问 vol 之前**（否则"检查"本身就是越界读）。
     *    小缓冲 ⇒ NO_SPACE，且**一个字节都不许碰**：连 struct_size 都不写。
     *    为什么必须由本函数判、而不是靠调用方先比宏：缓冲给小了是**静默越界写**
     *    —— 不可观测、没有任何判据会红，比"改签名破坏兼容"严重一个数量级
     *    （Lead 2026-11-12 裁定；且本仓反复出现"双路径假绿"，故不新增 _ex，直接改签名）。 */
    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol_bytes < (uint32_t)sizeof(*vol)) {
        return STFS_ERR_NO_SPACE;
    }
    /* 先把实例置"未装配"：任何一步失败都不许留下"看起来可用"的实例。 */
    for (i = 0u; i < (uint32_t)sizeof(*vol); i++) {
        ((uint8_t *)vol)[i] = 0u;
    }
    vol->struct_size = (uint32_t)sizeof(*vol);

    rc = stfs_tl_cache_init(&vol->cache);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_tl_gen_map_init(&vol->gen_map);
    if (rc != STFS_OK) {
        return rc;
    }
    if (volume_subject != NULL) {
        rc = stfs_tl_gen_map_register(&vol->gen_map, volume_subject);
        if (rc != STFS_OK) {
            return rc;                  /* 含 gen == 0 的拒绝：不猜一个世代 */
        }
    }
    rc = stfs_tl_hotpath_init(&vol->hotpath, &vol->cache, &vol->gen_map,
                              block_read, block_ctx, module_locate, module_ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    vol->ready = 1u;
    return STFS_OK;
}

stfs_status_t stfs_tl_volume_bind_ring(stfs_tl_volume_t *vol, void *mem, uint64_t bytes,
                                       uint32_t capacity)
{
    stfs_status_t rc;

    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ready == 0u) {
        return STFS_ERR_NOT_READY;      /* 未 bind 就挂 ring：先装配实例 */
    }
    vol->ring_ready = 0u;
    rc = stfs_tl_ring_init(mem, bytes, capacity, &vol->ring);
    if (rc != STFS_OK) {
        return rc;
    }
    vol->ring_ready = 1u;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 读路径与提交闸门                                                    */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_tl_volume_read(stfs_tl_volume_t *vol, const stfs_subject_t *subject,
                                  uint32_t bypass_cache, uint8_t *out, uint32_t out_cap,
                                  uint32_t *out_len)
{
    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ready == 0u) {
        return STFS_ERR_NOT_READY;
    }
    return stfs_tl_hot_read(&vol->hotpath, subject, bypass_cache, out, out_cap, out_len);
}

stfs_status_t stfs_tl_volume_stage(stfs_tl_volume_t *vol, const stfs_subject_t *subject,
                                   uint64_t value)
{
    stfs_gen_t gen = (stfs_gen_t)0u;
    stfs_status_t rc;

    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ready == 0u) {
        return STFS_ERR_NOT_READY;
    }
    /* 世代取**映射里的当前值**：暂存内容必须在"当前世代"下提交才有意义。 */
    rc = stfs_tl_gen_map_current(&vol->gen_map, subject, &gen);
    if (rc != STFS_OK) {
        return rc;
    }
    return stfs_tl_cache_stage(&vol->cache, subject, gen, value);
}

stfs_status_t stfs_tl_volume_commit(stfs_tl_volume_t *vol)
{
    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ready == 0u) {
        return STFS_ERR_NOT_READY;
    }
    return stfs_tl_cache_commit(&vol->cache);
}

stfs_status_t stfs_tl_volume_abort(stfs_tl_volume_t *vol)
{
    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ready == 0u) {
        return STFS_ERR_NOT_READY;
    }
    return stfs_tl_cache_stage_abort(&vol->cache);
}

/* ------------------------------------------------------------------ */
/* 失效                                                                */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_tl_volume_invalidate(stfs_tl_volume_t *vol, const stfs_subject_t *subject)
{
    stfs_gen_t gen = (stfs_gen_t)0u;
    stfs_status_t rc;

    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ready == 0u) {
        return STFS_ERR_NOT_READY;
    }
    rc = stfs_tl_gen_map_current(&vol->gen_map, subject, &gen);
    if (rc != STFS_OK) {
        return rc;                      /* 未登记 ⇒ 不猜一个世代去推进 */
    }
    /* **权威递增**：新世代必须严格大于当前值（契约，不是建议）。 */
    return stfs_tl_gen_map_bump(&vol->gen_map, subject, (stfs_gen_t)(gen + 1u));
}

stfs_status_t stfs_tl_volume_apply_invalidate(
    stfs_tl_volume_t *vol, const stfs_subject_invalidate_options_t *opts)
{
    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ready == 0u) {
        return STFS_ERR_NOT_READY;
    }
    return stfs_tl_subject_invalidate(&vol->gen_map, opts);
}

/* ------------------------------------------------------------------ */
/* 数据面 ring                                                         */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_tl_volume_batch_begin(stfs_tl_volume_t *vol, uint32_t opcode,
                                         uint64_t session_id, uint32_t *out_index)
{
    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ring_ready == 0u) {
        return STFS_ERR_NOT_READY;      /* 没挂 ring：如实说没就绪，不假装成功 */
    }
    return stfs_tl_ring_produce_begin(&vol->ring, opcode, session_id, out_index);
}

stfs_status_t stfs_tl_volume_batch_commit(stfs_tl_volume_t *vol, uint32_t index,
                                          uint32_t payload_len, uint32_t crc32c)
{
    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ring_ready == 0u) {
        return STFS_ERR_NOT_READY;
    }
    return stfs_tl_ring_produce_commit(&vol->ring, index, payload_len, crc32c);
}

stfs_status_t stfs_tl_volume_batch_abort(stfs_tl_volume_t *vol, uint32_t index)
{
    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->struct_size != (uint32_t)sizeof(*vol) || vol->ring_ready == 0u) {
        return STFS_ERR_NOT_READY;
    }
    return stfs_tl_ring_produce_abort(&vol->ring, index);
}
