/*
 * stfs_mountable.c — 共享夹具实现：可挂载卷（见同名 .h 的"最小步骤"）
 * 只用公开面：30 的几何推导 + 40 的 ledger_format / volume_open / volume_close。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "stfs_mountable.h"

#include <stdlib.h>
#include <string.h>

/* ---- 宿主回调（40 的 host fns；夹具自己的顺序分配器）----------------------- */

static stfs_status_t mnt_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                        stfs_cluster_t *out_cluster)
{
    stfs_mnt_t *m = (stfs_mnt_t *)cookie;

    (void)purpose;
    if (m == NULL || out_cluster == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (m->alloc_next + (uint64_t)count > m->alloc_limit) {
        return STFS_ERR_NO_SPACE;
    }
    *out_cluster = (stfs_cluster_t)m->alloc_next;
    m->alloc_next += (uint64_t)count;
    return STFS_OK;
}

static stfs_status_t mnt_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    stfs_mnt_t *m = (stfs_mnt_t *)cookie;

    (void)cluster;
    if (m == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    m->free_calls += 1u;   /* 顺序分配器不回收；只记"归还被要求过"这个事实 */
    return STFS_OK;
}

static int64_t mnt_now_ns(void *cookie)
{
    stfs_mnt_t *m = (stfs_mnt_t *)cookie;
    static int64_t tick = 1700000000000000000LL;

    (void)m;
    tick += 1000000LL;   /* 每次问都前进 1 ms：时间字段可判"变过" */
    return tick;
}

static stfs_status_t mnt_query_states(void *cookie, uint64_t first_cluster, uint32_t count,
                                      uint8_t *out_states)
{
    return stfs_mnt_query_states(cookie, first_cluster, count, out_states);
}

stfs_status_t stfs_mnt_query_states(void *cookie, uint64_t first_cluster, uint32_t count,
                                    uint8_t *out_states)
{
    stfs_mnt_t *m = (stfs_mnt_t *)cookie;
    uint32_t i;

    if (m == NULL || out_states == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < count; ++i) {
        out_states[i] = (first_cluster + (uint64_t)i < m->alloc_next) ? 2u : 0u;  /* 2 = USED */
    }
    return STFS_OK;
}

/* 注意：API 没有 NO_MEMORY 码。夹具**分配失败**用 `STFS_ERR_NOT_READY`
 * （= 环境没准备好），而不是 `INVALID_ARG`（那会把「我内存不够」说成「你参数错了」）。 */

/* ---- 建 / 格式化 / 挂载 ---------------------------------------------------- */

static void mnt_bind(stfs_mnt_t *m)
{
    stfs_meta_context_t *ctx = (stfs_meta_context_t *)m->ctx_storage;
    stfs_safepath_v1_t   sp;

    memset(ctx, 0, m->ctx_size);
    ctx->struct_size = (uint32_t)sizeof(*ctx);
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    (void)stfs_sp_get_safepath_v1(&sp);
    ctx->safepath = sp;

    ctx->storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    ctx->storage.safe.device = (stfs_handle_t)(uintptr_t)&m->fx;   /* 指针即句柄 */
    ctx->storage.safe.cluster_size = m->cluster_size;
    ctx->storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    ctx->storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;

    ctx->storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    ctx->storage.cluster_scratch = m->st_scratch;
    ctx->storage.cluster_scratch_bytes = m->st_scratch_bytes;
    ctx->storage.cache_memory = m->cache;
    ctx->storage.cache_slots = m->cache_slots;
    /* 2026-11-20：位图缓存的**事实大小**必须给 —— 30 的 open 用它按格式常量判"够不够"
     * （有指针却给 0 ⇒ 拒绝）。夹具这里按自己分配的字节数如实报。 */
    ctx->storage.cache_bytes = (uint32_t)((uint64_t)m->cache_slots *
                                          (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    ctx->storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    ctx->storage.geometry.cluster_size = m->cluster_size;
    ctx->storage.geometry.segment_count = 0u;   /* 交给包 30 的唯一推导 */

    ctx->stage_memory = m->stage;
    ctx->stage_bytes = m->stage_bytes;
    ctx->obj_scratch = m->obj_scratch;
    ctx->obj_scratch_bytes = m->obj_scratch_bytes;

    ctx->host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    ctx->host.cookie = m;
    ctx->host.alloc_clusters = mnt_alloc_clusters;
    ctx->host.free_clusters = mnt_free_clusters;
    ctx->host.now_ns = mnt_now_ns;
    ctx->host.query_states = mnt_query_states;
}

/** 分配器边界：用包 30 的**同一份**默认几何推导（夹具不复算规则）。 */
static void mnt_alloc_bounds(stfs_mnt_t *m)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint64_t per_cluster = (uint64_t)(m->cluster_size / 512u);
    uint32_t i;

    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (per_cluster == 0u ||
        stfs_st_geometry_default(m->sectors, m->cluster_size, &geo) != STFS_OK) {
        m->alloc_next = 1u;
        m->alloc_limit = 1u;
        return;
    }
    for (i = 0u; i < geo.segment_count; ++i) {
        clusters += (uint64_t)geo.segments[i].sectors / per_cluster;
    }
    m->alloc_next = 1u;            /* 簇 0 = "无对象"哨兵（40 的格式约定） */
    m->alloc_limit = clusters;
}

stfs_status_t stfs_mnt_init(stfs_mnt_t *m, uint64_t sectors, uint32_t cluster_size,
                            void *ctx_storage, uint32_t ctx_size)
{
    if (m == NULL || sectors == 0u || cluster_size == 0u || (cluster_size % 512u) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx_storage == NULL || ctx_size < (uint32_t)sizeof(stfs_meta_context_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(m, 0, sizeof(*m));
    m->sectors = sectors;
    m->cluster_size = cluster_size;
    m->ctx_storage = ctx_storage;
    m->ctx_size = ctx_size;
    m->image = (uint8_t *)calloc((size_t)sectors, 512u);
    if (m->image == NULL) {
        return STFS_ERR_NOT_READY;
    }
    /* 尺寸**不自己发明**：用 40 的两个公开公式（挂载时会按它们校验，见 ledger.c:2145-2155）。 */
    {
        uint32_t payload = cluster_size - (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;

        m->stage_bytes = (uint32_t)STFS_META_STAGE_BYTES(payload);
        m->obj_scratch_bytes = (uint32_t)STFS_META_OBJ_SCRATCH_BYTES(payload);
    }
    m->stage = (uint8_t *)calloc(1u, (size_t)m->stage_bytes);
    m->obj_scratch = (uint8_t *)calloc(1u, (size_t)m->obj_scratch_bytes);
    m->st_scratch_bytes = cluster_size;
    m->st_scratch = (uint8_t *)calloc(1u, (size_t)m->st_scratch_bytes);
    m->cache_slots = 8u;
    m->cache = (uint8_t *)calloc(1u, (size_t)m->cache_slots * 1024u);
    if (m->stage == NULL || m->obj_scratch == NULL || m->st_scratch == NULL ||
        m->cache == NULL) {
        stfs_mnt_release(m);
        return STFS_ERR_NOT_READY;
    }
    if (stfs_fx_init(&m->fx, m->image, sectors * 512u, cluster_size) != STFS_OK) {
        stfs_mnt_release(m);
        return STFS_ERR_INVALID_ARG;
    }
    m->volume = STFS_HANDLE_INVALID;
    m->open = 0;
    return STFS_OK;
}

stfs_status_t stfs_mnt_format(stfs_mnt_t *m, const char *label,
                              stfs_cluster_t root_log_cluster,
                              stfs_cluster_t checkpoint_cluster)
{
    stfs_meta_format_request_t req;
    uint32_t i;

    if (m == NULL || m->ctx_storage == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    mnt_bind(m);
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = m->cluster_size;
    req.boot_entry_count = 0u;
    req.root_log_cluster = root_log_cluster;
    req.checkpoint_cluster = checkpoint_cluster;
    req.crossfile_start_cluster = 0u;
    req.crossfile_clusters = 0u;
    req.journal_total_bytes = 0u;
    if (label != NULL) {
        for (i = 0u; i + 1u < (uint32_t)sizeof(req.label) && label[i] != '\0'; ++i) {
            req.label[i] = label[i];
        }
    }
    return stfs_meta_ledger_format((stfs_meta_context_t *)m->ctx_storage, &req, NULL);
}

stfs_status_t stfs_mnt_mount(stfs_mnt_t *m, uint32_t meta_flags)
{
    stfs_volume_open_options_t opts;
    stfs_volume_info_t         info;
    stfs_handle_t              vol = STFS_HANDLE_INVALID;
    stfs_status_t              rc;
    stfs_meta_context_t       *ctx;

    if (m == NULL || m->ctx_storage == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (m->open != 0) {
        return STFS_ERR_BUSY;
    }
    mnt_bind(m);                    /* 每次挂载都从干净上下文起步 */
    mnt_alloc_bounds(m);            /* 边界**必须**在挂载之前就位（建表会申请簇） */
    m->free_calls = 0u;
    ctx = (stfs_meta_context_t *)m->ctx_storage;
    ctx->flags = meta_flags;
    ctx->storage.flags = 0u;

    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "stfs-mnt";
    opts.flags = 0u;
    opts.cluster_size = m->cluster_size;
    opts.features = 0u;
    memset(&info, 0, sizeof(info));
    rc = stfs_meta_volume_open(ctx, &opts, &vol, &info);
    if (rc != STFS_OK) {
        return rc;                  /* 原样上浮（不把"没挂上"说成挂上了） */
    }
    m->volume = vol;
    m->open = 1;
    return STFS_OK;
}

void stfs_mnt_unmount(stfs_mnt_t *m)
{
    if (m != NULL && m->open != 0) {
        (void)stfs_meta_volume_close(m->volume);
        m->open = 0;
        m->volume = STFS_HANDLE_INVALID;
    }
}

void stfs_mnt_release(stfs_mnt_t *m)
{
    if (m == NULL) {
        return;
    }
    stfs_mnt_unmount(m);
    free(m->image);
    free(m->stage);
    free(m->obj_scratch);
    free(m->st_scratch);
    free(m->cache);
    m->image = NULL;
    m->stage = NULL;
    m->obj_scratch = NULL;
    m->st_scratch = NULL;
    m->cache = NULL;
}

stfs_meta_context_t *stfs_mnt_ctx(stfs_mnt_t *m)
{
    if (m == NULL || m->ctx_storage == NULL) {
        return NULL;
    }
    return (stfs_meta_context_t *)m->ctx_storage;
}

uint64_t stfs_mnt_reserve_tail(stfs_mnt_t *m, uint64_t count)
{
    if (m == NULL || count == 0u || m->alloc_limit <= (m->alloc_next + count)) {
        return 0u;
    }
    m->alloc_limit -= count;
    return m->alloc_limit;      /* 保留区首簇 = 缩小后的上界 */
}

stfs_handle_t stfs_mnt_volume(const stfs_mnt_t *m)
{
    if (m == NULL || m->open == 0) {
        return STFS_HANDLE_INVALID;
    }
    return m->volume;
}