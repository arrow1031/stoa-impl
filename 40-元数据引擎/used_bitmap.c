/*
 * used_bitmap.c — 包 40（元数据引擎）· v5（task-226 + task-237）：已用簇位图快照
 * ============================================================================
 * 提案：docs/PROPOSAL-分配器位图快照.md（A 路线：总账 v4→v5 尾追加指针，写点=干净卸载）。
 *
 * 两个入口：
 *   · 写点 stfs_meta_used_bitmap_write：干净卸载（ledger.c volume_close 里调）时，
 *     把当前对象图的已用簇集合算成位图 + 头，写成普通元数据对象
 *     （kind = STFS_META_OBJ_USED_BITMAP，指针 = 总账扩展 used_bitmap_cluster/clusters），
 *     再用一次总账提交把指针换新（txn_id +1；头里的 ledger_txn_id 记的就是这个预测值）。
 *     写开关 g_used_bitmap_on 默认 0 ⇒ 默认零行为零 I/O（关卷逐字不变）。
 *   · 读点 stfs_meta_alloc_walk_ex_fast：cursor==0 时先试快路径（读快照 + 校验 CRC +
 *     几何 + 与当前总账同 txn_id 同 epoch + 自含自身簇），任一条不过 ⇒ 回退慢路径
 *     stfs_meta_alloc_walk_ex（对象图全表）。快路径令牌相位 = 6（慢路径只用 0..5）。
 *
 * 安全（fail-safe 单向）：位图只可能「少用」（漏记）⇒ 被信任就会把在用簇发出去；
 *   所以校验任何一条不过都回退，绝不把用户卷判死、也绝不用一份脏快照。
 * 自举：快照对象自己的 extent 不从对象图可达 ⇒ 两个慢遍历都把它当一段 TABLE_ROOT 报出
 *   （ledger.c：alloc_walk_used + 分页 phase 1 的第 4 项），保护它不被分配器复用。
 *
 * ★task-237（去掉「位图 ≤128 簇」上限）：两种布局（head.reserved0 = layout 码）：
 *   · layout=0 INLINE：单对象 = 头 + 位图字节（旧 v5 快照，照读）；**新写只在
 *     头+位图 ≤ 一个簇载荷时**用它（小卷，如 ≤126 MiB@4 KiB）。
 *   · layout=1 CHUNKED：根对象（kind 8）= 头 + nchunks×16 B 分块表；位图切成 nchunks 个
 *     分块对象（kind = STFS_META_OBJ_USED_BITMAP_CHUNK=9，载荷 = 位图切片 ≤ 单对象上限）。
 *     覆盖上限从 ≈16 GiB@4 KiB 抬到 STFS_META_UB_MAX_CHUNKS(64) × 128 簇位图 ≈ 1 TiB@4 KiB
 *     （更大的卷：写点返回 OK 跳过、慢路径照旧——如实，不假装写了）。
 *     分块表字节由 head.bits_crc32c 保护；分块数据由对象层每簇 CRC + 载荷长度/簇数核对守住。
 *   · 旧读者（只认 inline）见 chunked 头 ⇒ 校验不过 ⇒ 回退慢路径（安全降级）。
 */
#include "meta_internal.h"

/* 写开关：默认关（默认行为逐字不变）。 */
static int g_used_bitmap_on = 0;

void stfs_meta_used_bitmap_set(int on)
{
    g_used_bitmap_on = (on != 0) ? 1 : 0;
}

uint32_t stfs_meta_used_bitmap_enabled(void)
{
    return (g_used_bitmap_on != 0) ? 1u : 0u;
}

static void ub_set(uint8_t *bits, uint64_t c)
{
    bits[c >> 3] = (uint8_t)(bits[c >> 3] | (uint8_t)(1u << (c & 7u)));
}

static uint32_t ub_get(const uint8_t *bits, uint64_t c)
{
    return (uint32_t)((bits[c >> 3] >> (c & 7u)) & 1u);
}

static void ub_clr(uint8_t *bits, uint64_t c)
{
    bits[c >> 3] = (uint8_t)(bits[c >> 3] & (uint8_t)~(uint8_t)(1u << (c & 7u)));
}

/* 写位图：走对象图全表（唯一真相来源）。 */
typedef struct ub_build_walk {
    uint8_t *bits;
    uint64_t cluster_count;
    uint64_t emitted;
} ub_build_walk_t;

static stfs_status_t ub_walk_set_bit(void *cookie, stfs_cluster_t first, uint32_t count,
                                      uint32_t kind)
{
    ub_build_walk_t *w = (ub_build_walk_t *)cookie;
    uint64_t c;

    (void)kind;
    if (w == NULL || w->bits == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (count == 0u) {
        return STFS_OK;
    }
    if ((uint64_t)first + (uint64_t)count > w->cluster_count) {
        return STFS_ERR_CORRUPT;   /* 对象图报出卷外簇 ⇒ 不写一份越界/少记的快照 */
    }
    for (c = 0u; c < (uint64_t)count; c++) {
        ub_set(w->bits, (uint64_t)first + c);
    }
    w->emitted += 1u;
    return STFS_OK;
}

/* ==========================================================================
 * 分块几何推导（写/读共用的唯一一份；只由 cc 与簇载荷推导）
 * ========================================================================== */
static uint32_t ub_nchunks(uint64_t cc, uint32_t payload_bytes)
{
    uint64_t bitmap_bytes = (cc + 7u) / 8u;
    uint64_t max_chunk = (uint64_t)STFS_META_OBJECT_MAX_CLUSTERS * (uint64_t)payload_bytes;
    uint64_t n;

    if (max_chunk == 0u || bitmap_bytes == 0u) {
        return 0u;
    }
    n = (bitmap_bytes + max_chunk - 1u) / max_chunk;
    if (n < 2u) {
        n = 2u;   /* chunked 布局恒 ≥2 块（最小卷上也把分块表/多块读路径走到） */
    }
    if (n > (uint64_t)STFS_META_UB_MAX_CHUNKS) {
        return 0u;   /* 超过块表上限 ⇒ 卷太大：写点跳过、慢路径照旧 */
    }
    return (uint32_t)n;
}

static uint32_t ub_chunk_bytes_of(uint32_t bitmap_bytes, uint32_t nchunks)
{
    return (bitmap_bytes + nchunks - 1u) / nchunks;
}

static uint32_t ub_chunk_len_of(uint32_t bitmap_bytes, uint32_t chunk_bytes, uint32_t ci)
{
    uint64_t start = (uint64_t)ci * (uint64_t)chunk_bytes;
    uint64_t end;

    if (chunk_bytes == 0u || start >= (uint64_t)bitmap_bytes) {
        return 0u;
    }
    end = start + (uint64_t)chunk_bytes;
    if (end > (uint64_t)bitmap_bytes) {
        end = (uint64_t)bitmap_bytes;
    }
    return (uint32_t)(end - start);
}

stfs_status_t stfs_meta_used_bitmap_write(stfs_meta_context_t *ctx)
{
    stfs_meta_used_bitmap_head_t hd;
    stfs_meta_object_desc_t desc;
    stfs_meta_ledger_commit_t edit;
    stfs_meta_commit_result_t cres;
    stfs_meta_used_extent_stats_t ws;
    ub_build_walk_t w;
    uint8_t *payload;
    uint8_t *bits;
    uint64_t cc;
    uint64_t predicted_txn;
    uint32_t bitmap_bytes;
    uint32_t inline_payload;
    uint32_t need_stage;
    uint32_t chunked = 0u;
    uint32_t nchunks = 0u;
    uint32_t chunk_bytes = 0u;
    uint32_t root_payload = 0u;
    uint32_t clusters = 0u;           /* inline：根对象簇数；chunked：根对象簇数 */
    uint32_t max_obj_clusters;
    uint32_t built = 0u;
    uint32_t root_clusters = 0u;
    stfs_cluster_t snap_cluster = 0u;
    stfs_cluster_t old_cluster;
    uint32_t old_clusters;
    uint32_t ci;
    stfs_status_t rc;

    if (g_used_bitmap_on == 0) {
        return STFS_OK;                                         /* 开关默认关：零行为 */
    }
    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->state != STFS_META_STATE_OPEN) {
        return STFS_OK;                                         /* 非 OPEN（关闭收尾后期）不写 */
    }
    if (ctx->read_only != 0u || ctx->view_snapshot != 0u || ctx->view_subvol != 0u) {
        return STFS_OK;
    }
    if (stfs_meta_ctx_i(ctx)->subvol_writeback != 0u || ctx->tables_present == 0u) {
        return STFS_OK;
    }
    if (stfs_meta_batch_of(ctx) != NULL || stfs_meta_ctx_i(ctx)->cg_count != 0u) {
        return STFS_OK;                                         /* 批 / 组还有未落笔：不插队 */
    }
    cc = (uint64_t)ctx->storage.cluster_count;
    if (cc == 0u || ctx->payload_bytes <= STFS_META_OBJECT_HEAD_BYTES) {
        return STFS_OK;
    }
    bitmap_bytes = (uint32_t)((cc + 7u) / 8u);
    inline_payload = (uint32_t)sizeof(stfs_meta_used_bitmap_head_t) + bitmap_bytes;
    /* 小卷（头+位图 ≤ 一个簇载荷）→ inline；否则分块（task-237）。 */
    if (inline_payload > ctx->payload_bytes) {
        chunked = 1u;
    }
    if (chunked == 0u) {
        root_payload = inline_payload;
        clusters = stfs_meta_object_clusters_for(inline_payload, ctx->payload_bytes);
        if (clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
            return STFS_OK;
        }
        root_clusters = clusters;
        max_obj_clusters = clusters;
        need_stage = inline_payload;
    } else {
        nchunks = ub_nchunks(cc, ctx->payload_bytes);
        if (nchunks == 0u) {
            return STFS_OK;                                     /* 卷太大（>64 块）：不写，慢路径照旧 */
        }
        chunk_bytes = ub_chunk_bytes_of(bitmap_bytes, nchunks);
        root_payload = (uint32_t)sizeof(stfs_meta_used_bitmap_head_t) +
                       nchunks * (uint32_t)sizeof(stfs_meta_used_bitmap_chunk_t);
        root_clusters = stfs_meta_object_clusters_for(root_payload, ctx->payload_bytes);
        if (root_clusters == 0u || root_clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
            return STFS_OK;
        }
        max_obj_clusters = root_clusters;
        for (ci = 0u; ci < nchunks; ci++) {
            uint32_t len = ub_chunk_len_of(bitmap_bytes, chunk_bytes, ci);
            uint32_t k = stfs_meta_object_clusters_for(len, ctx->payload_bytes);

            if (len == 0u || k == 0u || k > max_obj_clusters) {
                max_obj_clusters = (k > max_obj_clusters) ? k : max_obj_clusters;
            }
        }
        need_stage = root_payload + bitmap_bytes;              /* 载体 = [头][网表][位图] */
    }
    if (ctx->stage_memory == NULL || ctx->stage_bytes < need_stage) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (ctx->obj_scratch == NULL ||
        (uint64_t)ctx->obj_scratch_bytes <
            (uint64_t)max_obj_clusters * (uint64_t)ctx->payload_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    payload = ctx->stage_memory;
    bits = payload + (chunked != 0u ? root_payload : (uint32_t)sizeof(stfs_meta_used_bitmap_head_t));
    memset(payload, 0, need_stage);
    /* 1. 走对象图全表 → 位（保留区 + 表根/分片 + 冻结视图 + 主体行对象/映射/数据） */
    w.bits = bits;
    w.cluster_count = cc;
    w.emitted = 0u;
    memset(&ws, 0, sizeof(ws));
    ws.struct_size = (uint32_t)sizeof(ws);
    rc = stfs_meta_alloc_walk_used((stfs_handle_t)(uintptr_t)ctx, ub_walk_set_bit, &w, &ws);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ws.incomplete != 0u) {
        return STFS_OK;                                          /* 枚举不完整 ⇒ 不写（写了就是少记） */
    }

    /* 2'. task-237：旧快照（根 + chunked 分块）在本次提交成功后会被释放 ⇒ 位图里先把它们清掉。
     * 否则新位图会把「刚被释放的旧快照簇」仍记成已用（快路径多报已用 ⇒ 与慢路径不一致的假占用）。 */
    {
        uint64_t oc = (uint64_t)ctx->ledger.used_bitmap_cluster;
        uint32_t opc = ctx->ledger.used_bitmap_clusters;
        uint32_t k2;

        if (oc != 0u && opc != 0u) {
            stfs_meta_object_head_t ooh;
            const uint8_t *opl = NULL;
            stfs_status_t orc = stfs_meta_object_load(ctx, (stfs_cluster_t)oc, opc,
                                                      (uint32_t)STFS_META_OBJ_USED_BITMAP,
                                                      &ooh, &opl);
            if (orc == STFS_OK && opl != NULL &&
                ooh.payload_len >= (uint32_t)sizeof(stfs_meta_used_bitmap_head_t)) {
                const stfs_meta_used_bitmap_head_t *oh =
                    (const stfs_meta_used_bitmap_head_t *)(const void *)opl;
                if (oh->magic == STFS_META_USED_BITMAP_MAGIC &&
                    oh->reserved0 == (uint32_t)STFS_META_UB_LAYOUT_CHUNKED &&
                    (((uint64_t)ooh.payload_len - (uint64_t)sizeof(*oh)) %
                         (uint64_t)sizeof(stfs_meta_used_bitmap_chunk_t)) == 0u) {
                    uint32_t on = (ooh.payload_len - (uint32_t)sizeof(*oh)) /
                                  (uint32_t)sizeof(stfs_meta_used_bitmap_chunk_t);
                    if (on <= (uint32_t)STFS_META_UB_MAX_CHUNKS) {
                        uint32_t oi;
                        for (oi = 0u; oi < on; oi++) {
                            stfs_meta_used_bitmap_chunk_t oe;

                            memcpy(&oe, opl + sizeof(*oh) + (uint64_t)oi * (uint64_t)sizeof(oe),
                                   sizeof(oe));
                            if (oe.cluster == 0u || oe.clusters == 0u ||
                                oe.clusters > (uint32_t)STFS_META_OBJECT_MAX_CLUSTERS) {
                                continue;
                            }
                            for (k2 = 0u; k2 < oe.clusters; k2++) {
                                uint64_t c = (uint64_t)oe.cluster + (uint64_t)k2;
                                if (c < cc) { ub_clr(bits, c); }
                            }
                        }
                    }
                }
            }
            for (k2 = 0u; k2 < opc; k2++) {
                uint64_t c = (uint64_t)oc + (uint64_t)k2;
                if (c < cc) { ub_clr(bits, c); }
            }
        }
    }
    /* 2. 为快照对象分配簇，并把这些簇也标进位图（自含） */
    {
        stfs_meta_used_bitmap_chunk_t *tab =
            (stfs_meta_used_bitmap_chunk_t *)(void *)(payload + sizeof(stfs_meta_used_bitmap_head_t));
        uint32_t k;

        rc = stfs_meta_alloc_clusters(ctx, root_clusters, (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                      &snap_cluster);
        if (rc != STFS_OK) {
            return rc;
        }
        if ((uint64_t)snap_cluster + (uint64_t)root_clusters > cc) {
            (void)stfs_meta_object_free(ctx, snap_cluster, root_clusters);
            return STFS_OK;                                      /* 几何对不上：放弃写 */
        }
        if (chunked != 0u) {
            for (ci = 0u; ci < nchunks; ci++) {
                uint32_t len = ub_chunk_len_of(bitmap_bytes, chunk_bytes, ci);
                uint32_t ck = stfs_meta_object_clusters_for(len, ctx->payload_bytes);
                stfs_cluster_t ccl = 0u;

                rc = stfs_meta_alloc_clusters(ctx, ck, (uint32_t)STFS_ST_PURPOSE_NORMAL, &ccl);
                if (rc != STFS_OK) {
                    (void)stfs_meta_object_free(ctx, snap_cluster, root_clusters);
                    while (ci > 0u) {
                        ci--;
                        (void)stfs_meta_object_free(ctx, tab[ci].cluster, tab[ci].clusters);
                    }
                    return rc;
                }
                if ((uint64_t)ccl + (uint64_t)ck > cc) {
                    (void)stfs_meta_object_free(ctx, ccl, ck);
                    (void)stfs_meta_object_free(ctx, snap_cluster, root_clusters);
                    while (ci > 0u) {
                        ci--;
                        (void)stfs_meta_object_free(ctx, tab[ci].cluster, tab[ci].clusters);
                    }
                    return STFS_OK;
                }
                tab[ci].cluster = ccl;
                tab[ci].clusters = ck;
                tab[ci].reserved0 = 0u;
            }
            for (ci = 0u; ci < nchunks; ci++) {
                for (k = 0u; k < tab[ci].clusters; k++) {
                    ub_set(bits, (uint64_t)tab[ci].cluster + (uint64_t)k);
                }
            }
        }
        for (k = 0u; k < root_clusters; k++) {
            ub_set(bits, (uint64_t)snap_cluster + (uint64_t)k);
        }
    }
    /* 3. 头 + 对象（obj_scratch 为内容缓冲）；ledger_txn_id 记的是即将到来的那次提交 */
    predicted_txn = (uint64_t)ctx->ledger.txn_id + 1u;
    memset(&hd, 0, sizeof(hd));
    hd.magic = STFS_META_USED_BITMAP_MAGIC;
    hd.struct_size = (uint32_t)sizeof(hd);
    hd.version = (uint32_t)STFS_META_FORMAT_VERSION;
    hd.ledger_txn_id = predicted_txn;
    hd.epoch = ctx->ledger.epoch;
    hd.cluster_count = (uint32_t)cc;
    hd.cluster_size = ctx->ledger.cluster_size;
    hd.bitmap_bytes = bitmap_bytes;
    hd.reserved0 = (chunked != 0u) ? (uint32_t)STFS_META_UB_LAYOUT_CHUNKED
                                   : (uint32_t)STFS_META_UB_LAYOUT_INLINE;
    if (chunked != 0u) {
        stfs_meta_used_bitmap_chunk_t *tab =
            (stfs_meta_used_bitmap_chunk_t *)(void *)(payload + sizeof(stfs_meta_used_bitmap_head_t));
        uint32_t table_bytes = nchunks * (uint32_t)sizeof(stfs_meta_used_bitmap_chunk_t);

        for (ci = 0u; ci < nchunks; ci++) {
            uint32_t len = ub_chunk_len_of(bitmap_bytes, chunk_bytes, ci);

            tab[ci].reserved0 =
                stfs_sp_crc32c(bits + (uint64_t)ci * (uint64_t)chunk_bytes, len);   /* 块内位图 CRC */
        }
        hd.bits_crc32c = stfs_sp_crc32c(payload + sizeof(stfs_meta_used_bitmap_head_t),
                                        table_bytes);
    } else {
        hd.bits_crc32c = stfs_sp_crc32c(bits, bitmap_bytes);
    }
    hd.crc32c = stfs_sp_crc32c((const uint8_t *)&hd,
                               offsetof(stfs_meta_used_bitmap_head_t, crc32c));
    memcpy(payload, &hd, sizeof(hd));
    memset(&desc, 0, sizeof(desc));
    desc.kind = (uint32_t)STFS_META_OBJ_USED_BITMAP;
    desc.id = 1u;
    desc.gen = 1u;
    desc.epoch = ctx->ledger.epoch;
    rc = stfs_meta_object_build(&desc, payload, root_payload, ctx->obj_scratch,
                                (uint32_t)((uint64_t)root_clusters * (uint64_t)ctx->payload_bytes),
                                ctx->payload_bytes, &built);
    if (rc != STFS_OK || built != root_clusters) {
        (void)stfs_meta_object_free(ctx, snap_cluster, root_clusters);
        return (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
    }
    rc = stfs_meta_object_write_prepared(ctx, snap_cluster, root_clusters, ctx->obj_scratch);
    if (rc != STFS_OK) {
        (void)stfs_meta_object_free(ctx, snap_cluster, root_clusters);
        return rc;
    }
    if (chunked != 0u) {
        const stfs_meta_used_bitmap_chunk_t *tab =
            (const stfs_meta_used_bitmap_chunk_t *)(const void *)(payload + sizeof(stfs_meta_used_bitmap_head_t));

        for (ci = 0u; ci < nchunks; ci++) {
            uint32_t len = ub_chunk_len_of(bitmap_bytes, chunk_bytes, ci);
            stfs_meta_object_desc_t cdesc;

            memset(&cdesc, 0, sizeof(cdesc));
            cdesc.kind = (uint32_t)STFS_META_OBJ_USED_BITMAP_CHUNK;
            cdesc.id = (uint64_t)ci + 1u;
            cdesc.gen = 1u;
            cdesc.epoch = ctx->ledger.epoch;
            built = 0u;
            rc = stfs_meta_object_build(&cdesc, bits + (uint64_t)ci * (uint64_t)chunk_bytes, len,
                                        ctx->obj_scratch,
                                        (uint32_t)((uint64_t)tab[ci].clusters * (uint64_t)ctx->payload_bytes),
                                        ctx->payload_bytes, &built);
            if (rc != STFS_OK || built != tab[ci].clusters) {
                rc = (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
                break;
            }
            rc = stfs_meta_object_write_prepared(ctx, tab[ci].cluster, tab[ci].clusters,
                                                 ctx->obj_scratch);
            if (rc != STFS_OK) {
                break;
            }
        }
        if (rc != STFS_OK) {
            for (ci = 0u; ci < nchunks; ci++) {
                (void)stfs_meta_object_free(ctx, tab[ci].cluster, tab[ci].clusters);
            }
            (void)stfs_meta_object_free(ctx, snap_cluster, root_clusters);
            return rc;
        }
    }
    /* 4. 总账提交：把指针换新（一次提交点）。预测的 txn_id = ctx->ledger.txn_id + 1。 */
    old_cluster = ctx->ledger.used_bitmap_cluster;
    old_clusters = ctx->ledger.used_bitmap_clusters;
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit);
    edit.used_bitmap_cluster = snap_cluster;
    edit.used_bitmap_clusters = root_clusters;
    memset(&cres, 0, sizeof(cres));
    cres.struct_size = (uint32_t)sizeof(cres);
#ifdef STFS_META_MUTANT_UB_NO_WRITE
    (void)stfs_meta_object_free(ctx, snap_cluster, root_clusters);
    return STFS_OK;   /* 变异：删写点（快照不写、指针不换）⇒ 读快路径必回退慢路径 */
#endif
    rc = stfs_meta_ledger_commit(ctx, &edit, &cres);
    if (rc != STFS_OK) {
        if (cres.committed == 0u) {
            (void)stfs_meta_object_free(ctx, snap_cluster, root_clusters);
        }
        return rc;
    }
    if (old_cluster != 0u && old_clusters != 0u) {
        /* 旧快照对象：若它是 chunked 根，先尽力把分块对象也释放（读不出就只放根——**
         * 不因为回收失败影响本笔已提交的写点结论**）。 */
        stfs_meta_object_head_t ooh;
        const uint8_t *opl = NULL;
        stfs_status_t orc = stfs_meta_object_load(ctx, old_cluster, old_clusters,
                                                  (uint32_t)STFS_META_OBJ_USED_BITMAP, &ooh, &opl);
        if (orc == STFS_OK && opl != NULL &&
            ooh.payload_len >= (uint32_t)sizeof(stfs_meta_used_bitmap_head_t)) {
            const stfs_meta_used_bitmap_head_t *oh = (const stfs_meta_used_bitmap_head_t *)(const void *)opl;
            if (oh->magic == STFS_META_USED_BITMAP_MAGIC &&
                oh->reserved0 == (uint32_t)STFS_META_UB_LAYOUT_CHUNKED &&
                (ooh.payload_len - (uint32_t)sizeof(stfs_meta_used_bitmap_head_t)) %
                        (uint32_t)sizeof(stfs_meta_used_bitmap_chunk_t) == 0u) {
                uint32_t on = (ooh.payload_len - (uint32_t)sizeof(stfs_meta_used_bitmap_head_t)) /
                              (uint32_t)sizeof(stfs_meta_used_bitmap_chunk_t);
                if (on <= (uint32_t)STFS_META_UB_MAX_CHUNKS) {
                    const stfs_meta_used_bitmap_chunk_t *otab =
                        (const stfs_meta_used_bitmap_chunk_t *)(const void *)(opl + sizeof(stfs_meta_used_bitmap_head_t));
                    uint32_t i2;
                    for (i2 = 0u; i2 < on; i2++) {
                        if (otab[i2].cluster != 0u && otab[i2].clusters != 0u &&
                            otab[i2].clusters <= (uint32_t)STFS_META_OBJECT_MAX_CLUSTERS) {
                            (void)stfs_meta_object_free(ctx, otab[i2].cluster, otab[i2].clusters);
                        }
                    }
                }
            }
        }
        (void)stfs_meta_object_free(ctx, old_cluster, old_clusters);
    }
    return STFS_OK;
}

/* ==========================================================================
 * 读点：快路径（分页；令牌相位 = UB_WALK_FAST_PHASE，**task-248 起 = 续扫位置**）
 * ============================================================================
 * 令牌语义（对调用方仍是不透明 64 位、只原样回传）：
 *   高 4 位 = 相位 6（慢路径只用 0..5）；bit59 = 布局（0 inline / 1 chunked）；
 *   chunked：bits[52..58] = 分块号、bits[0..51] = **块内位偏移**；
 *   inline ：bits[0..51] = 全局位偏移 c（簇号）。
 *   续扫直接从该位置起扫（不再从位 0 重扫整张位图，也不再按 run 下标重数），
 *   且分页第 2 页起走**轻校验**（根/表/头 CRC/几何/同代照旧每页核；分块块体与自含
 *   只在第 1 页全量核，续页按需懒装块并逐块核 payload 长+块位图 CRC）⇒ 大卷分页不再
 *   每页付一次「读全部块」的固定成本。
 * ========================================================================== */
#define UB_WALK_FAST_PHASE 6u   /* 慢路径令牌相位只用 0..5（ledger.c） */
#define UB_TOK_MODE_BIT (UINT64_C(1) << 59)
#define UB_TOK_MASK_OFF UINT64_C(0xFFFFFFFFFFFFF)
#define UB_TOK(off) ((((uint64_t)UB_WALK_FAST_PHASE & UINT64_C(0xF)) << 60) |    \
                     ((uint64_t)(off) & UB_TOK_MASK_OFF))
#define UB_TOK_CH(ci, bit) ((((uint64_t)UB_WALK_FAST_PHASE & UINT64_C(0xF)) << 60) | \
                            UB_TOK_MODE_BIT | ((((uint64_t)(ci)) & UINT64_C(0x7F)) << 52) | \
                            ((uint64_t)(bit) & UB_TOK_MASK_OFF))
#define UB_PHASE(t) ((uint32_t)(((t) >> 60) & UINT64_C(0xF)))
#define UB_IS_CH(t) (((t) & UB_TOK_MODE_BIT) != 0u)
#define UB_CH(t) ((uint32_t)(((t) >> 52) & UINT64_C(0x7F)))
#define UB_OFF(t) ((uint64_t)((t) & UB_TOK_MASK_OFF))

/* 位图来源（inline 一块 / chunked 多块）：校验一次，遍历阶段按需 lazily 装块。 */
typedef struct ub_src {
    stfs_meta_context_t *ctx;
    uint32_t cc;
    uint32_t mode;               /* 0 = inline / 1 = chunked */
    const uint8_t *bits;         /* inline：obj_scratch 内的位图字节 */
    uint32_t bitmap_bytes;
    uint32_t nchunks;
    uint32_t chunk_bytes;        /* 每块最多覆盖的位图字节数 */
    /* chunked 懒装块缓存（obj_scratch 被下一次对象读覆盖 ⇒ 每次都要重装） */
    uint32_t cache_ci;
    const uint8_t *cache_bits;
    uint32_t cache_len;
    int cache_valid;
    int err;
    stfs_meta_used_bitmap_chunk_t tab[STFS_META_UB_MAX_CHUNKS];
} ub_src_t;

static stfs_status_t ub_chunk_load(stfs_meta_context_t *ctx, const ub_src_t *s, uint32_t ci,
                                   const uint8_t **out_bits, uint32_t *out_len)
{
    stfs_meta_object_head_t oh;
    const uint8_t *pl = NULL;
    uint32_t len;
    stfs_status_t rc;

    if (s == NULL || ci >= s->nchunks || out_bits == NULL || out_len == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    len = ub_chunk_len_of(s->bitmap_bytes, s->chunk_bytes, ci);
    if (len == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    rc = stfs_meta_object_load(ctx, s->tab[ci].cluster, s->tab[ci].clusters,
                               (uint32_t)STFS_META_OBJ_USED_BITMAP_CHUNK, &oh, &pl);
    if (rc != STFS_OK || pl == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
#ifndef STFS_META_MUTANT_UB_TRUST
    if (oh.payload_len != len) {
        return STFS_ERR_NOT_SUPPORTED;                  /* 分块载荷长度不符 ⇒ 回退 */
    }
    if (s->tab[ci].reserved0 != stfs_sp_crc32c(pl, len)) {
        return STFS_ERR_NOT_SUPPORTED;                  /* 块位图被改坏 ⇒ 回退（与 inline 的 bits_crc 同一道） */
    }
#else
    (void)oh;
#endif
    *out_bits = pl;
    *out_len = len;
    return STFS_OK;
}

/* 位 c 的值。chunked 时按需装块（失败置 s->err，调用方按错误回退/上浮）。 */
static uint32_t ub_src_bit(ub_src_t *s, uint64_t c)
{
    uint64_t chunk_bits;
    uint32_t ci;
    uint32_t bit_in;

    if (s == NULL || c >= (uint64_t)s->cc) {
        return 0u;
    }
    if (s->mode == 0u) {
        return ub_get(s->bits, c);
    }
    chunk_bits = (uint64_t)s->chunk_bytes * 8u;
    if (chunk_bits == 0u) {
        s->err = 1;
        return 0u;
    }
    ci = (uint32_t)(c / chunk_bits);
    bit_in = (uint32_t)(c - (uint64_t)ci * chunk_bits);
    if (ci >= s->nchunks) {
        return 0u;
    }
    if (s->cache_valid == 0 || s->cache_ci != ci) {
        const uint8_t *cb = NULL;
        uint32_t cl = 0u;
        stfs_status_t rc = ub_chunk_load(s->ctx, s, ci, &cb, &cl);
        if (rc != STFS_OK) {
            s->err = 1;
            s->cache_valid = 0;
            return 0u;
        }
        s->cache_bits = cb;
        s->cache_len = cl;
        s->cache_ci = ci;
        s->cache_valid = 1;
    }
    if ((uint64_t)bit_in >= (uint64_t)s->cache_len * 8u) {
        return 0u;
    }
    return (uint32_t)((s->cache_bits[bit_in >> 3] >> (bit_in & 7u)) & 1u);
}

/* 读快照 + 全量校验。OK 时 s 就绪（inline 指 obj_scratch 内字节；chunked 只持有表 +
 * 懒装块）。任何一条不过一律 STFS_ERR_NOT_SUPPORTED（= 回退慢路径，不把用户卷判死）。 */
static stfs_status_t ub_src_load(stfs_meta_context_t *ctx, ub_src_t *s, int full)
{
    /* full=1：第 1 页（cursor==0）⇒ 分块全量校验（逐块可读 + 自含）。
     * full=0：续页轻校验（根/头/表/几何/同代/表项结构照核；块体与自含不在每页重做，
     *         块体改由 ub_chunk_load 懒装时逐块核 payload 长 + 块位图 CRC）。 */
    stfs_meta_object_head_t oh;
    const uint8_t *pl = NULL;
    const stfs_meta_used_bitmap_head_t *h;
    stfs_cluster_t p = ctx->ledger.used_bitmap_cluster;
    uint32_t pc = ctx->ledger.used_bitmap_clusters;
    uint32_t cc;
    uint32_t k;
    stfs_status_t rc;

    memset(s, 0, sizeof(*s));
    s->ctx = ctx;
    if (p == 0u || pc == 0u || pc > STFS_META_OBJECT_MAX_CLUSTERS) {
        return STFS_ERR_NOT_SUPPORTED;                  /* 没有快照 ⇒ 回退 */
    }
    if (ctx->obj_scratch == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    rc = stfs_meta_object_load(ctx, p, pc, (uint32_t)STFS_META_OBJ_USED_BITMAP, &oh, &pl);
    if (rc != STFS_OK || pl == NULL) {
        return STFS_ERR_NOT_SUPPORTED;                  /* 读不出 / 簇 CRC 坏 ⇒ 回退 */
    }
    h = (const stfs_meta_used_bitmap_head_t *)(const void *)pl;
#ifdef STFS_META_MUTANT_UB_TRUST
    /* 变异：删全部回退判据（头/位图 CRC、几何、同代、自含）⇒ 「不符必须回退」断言必红。
     * 结构上仍按头里的 layout 把块表装起来（否则连"被信任的脏快照"都装不上）。 */
    s->cc = h->cluster_count;
    s->bitmap_bytes = h->bitmap_bytes;
    s->mode = (h->reserved0 == (uint32_t)STFS_META_UB_LAYOUT_CHUNKED) ? 1u : 0u;
    if (s->mode == 0u) {
        s->bits = pl + sizeof(*h);
        return STFS_OK;
    }
    {
        uint32_t n = ub_nchunks((uint64_t)s->cc, ctx->payload_bytes);
        uint32_t table_bytes;

        if (n == 0u || oh.payload_len < (uint32_t)sizeof(*h)) {
            return STFS_ERR_NOT_SUPPORTED;
        }
        table_bytes = n * (uint32_t)sizeof(stfs_meta_used_bitmap_chunk_t);
        if ((uint64_t)sizeof(*h) + (uint64_t)table_bytes > (uint64_t)oh.payload_len) {
            return STFS_ERR_NOT_SUPPORTED;
        }
        s->nchunks = n;
        s->chunk_bytes = ub_chunk_bytes_of(s->bitmap_bytes, n);
        memcpy(s->tab, pl + sizeof(*h), table_bytes);
        (void)k; (void)cc;
        return STFS_OK;
    }
#else
    if (oh.payload_len < (uint32_t)sizeof(*h)) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    /* 盘上格式宽度字段不符 ⇒ **只能 CORRUPT**（不是本格式的记录；2026-10-25 裁定 / legacy_width_guard）。
     * 上游 ub_walk_page 行为不变：cursor==0 时任何非 OK 都映射回 NOT_SUPPORTED 回退慢路径。 */
    if (h->struct_size != (uint32_t)sizeof(*h)) {
        return STFS_ERR_CORRUPT;
    }
    if (h->magic != STFS_META_USED_BITMAP_MAGIC || h->version != STFS_META_FORMAT_VERSION ||
        (h->reserved0 != (uint32_t)STFS_META_UB_LAYOUT_INLINE &&
         h->reserved0 != (uint32_t)STFS_META_UB_LAYOUT_CHUNKED)) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    cc = (uint32_t)ctx->storage.cluster_count;
    if (cc == 0u || h->cluster_count != cc || h->cluster_size != ctx->ledger.cluster_size ||
        h->bitmap_bytes != (cc + 7u) / 8u) {
        return STFS_ERR_NOT_SUPPORTED;                  /* 几何不符 ⇒ 回退 */
    }
    if (h->ledger_txn_id != (uint64_t)ctx->ledger.txn_id || h->epoch != ctx->ledger.epoch) {
        return STFS_ERR_NOT_SUPPORTED;                  /* 与实况不同代 ⇒ 回退（绝不用脏快照） */
    }
    if (h->crc32c != stfs_sp_crc32c(pl, offsetof(stfs_meta_used_bitmap_head_t, crc32c))) {
        return STFS_ERR_NOT_SUPPORTED;                  /* 头被改坏 ⇒ 回退 */
    }
    s->cc = cc;
    s->bitmap_bytes = h->bitmap_bytes;
    if (h->reserved0 == (uint32_t)STFS_META_UB_LAYOUT_INLINE) {
        const uint8_t *bits = pl + sizeof(*h);

        if ((uint64_t)h->bitmap_bytes + (uint64_t)sizeof(*h) != (uint64_t)oh.payload_len) {
            return STFS_ERR_NOT_SUPPORTED;
        }
        if (h->bits_crc32c != stfs_sp_crc32c(bits, h->bitmap_bytes)) {
            return STFS_ERR_NOT_SUPPORTED;              /* 位图被改坏 ⇒ 回退 */
        }
        /* 自含：快照对象自己的簇必须标成已用（不然挂载方会把在位快照发出去） */
        for (k = 0u; k < pc; k++) {
            uint64_t c = (uint64_t)p + (uint64_t)k;

            if (c >= (uint64_t)cc || ub_get(bits, c) == 0u) {
                return STFS_ERR_NOT_SUPPORTED;
            }
        }
        s->mode = 0u;
        s->bits = bits;
        return STFS_OK;
    }
    /* chunked：根载荷 = 头 + 块表；位图在块对象里（kind 9） */
    {
        uint32_t n = ub_nchunks((uint64_t)cc, ctx->payload_bytes);
        uint32_t table_bytes;
        uint32_t ci;

        if (n == 0u) {
            return STFS_ERR_NOT_SUPPORTED;
        }
        table_bytes = n * (uint32_t)sizeof(stfs_meta_used_bitmap_chunk_t);
        if ((uint64_t)sizeof(*h) + (uint64_t)table_bytes != (uint64_t)oh.payload_len) {
            return STFS_ERR_NOT_SUPPORTED;
        }
        if (h->bits_crc32c != stfs_sp_crc32c(pl + sizeof(*h), table_bytes)) {
            return STFS_ERR_NOT_SUPPORTED;              /* 块表被改坏 ⇒ 回退 */
        }
        s->nchunks = n;
        s->chunk_bytes = ub_chunk_bytes_of(h->bitmap_bytes, n);
        memcpy(s->tab, pl + sizeof(*h), table_bytes);
        for (ci = 0u; ci < n; ci++) {
            uint32_t len = ub_chunk_len_of(h->bitmap_bytes, s->chunk_bytes, ci);
            uint32_t want;
            uint64_t a, b;
            uint32_t k2;

            if (len == 0u) {
                return STFS_ERR_NOT_SUPPORTED;
            }
            want = stfs_meta_object_clusters_for(len, ctx->payload_bytes);
            if (want == 0u ||
                want > (uint32_t)STFS_META_OBJECT_MAX_CLUSTERS || s->tab[ci].clusters != want ||
                s->tab[ci].cluster == 0u ||
                (uint64_t)s->tab[ci].cluster + (uint64_t)want > (uint64_t)cc) {
                return STFS_ERR_NOT_SUPPORTED;
            }
            a = (uint64_t)s->tab[ci].cluster;
            b = a + (uint64_t)want;
            if (a < (uint64_t)p + (uint64_t)pc && (uint64_t)p < b) {
                return STFS_ERR_NOT_SUPPORTED;          /* 块与根重叠 ⇒ 回退 */
            }
            for (k2 = 0u; k2 < ci; k2++) {
                uint64_t c2 = (uint64_t)s->tab[k2].cluster;
                uint64_t d2 = c2 + (uint64_t)s->tab[k2].clusters;

                if (a < d2 && c2 < b) {
                    return STFS_ERR_NOT_SUPPORTED;      /* 块间重叠 ⇒ 回退 */
                }
            }
        }
        s->mode = 1u;
#ifdef STFS_META_MUTANT_UB_FULL_REVAL
        (void)full;   /* 变异 M4：续页也当全量重核所有块（= 旧行为，每页付一次全量校验成本） */
        full = 1;
#endif
        if (full == 0) {
            return STFS_OK;              /* 续页：块体不在每页重读重核（懒装时逐块核） */
        }
        /* 逐块可读（结构/长度/簇数由 ub_chunk_load 核）+ 自含：根本身与所有分块对象的簇
         * 都必须标为已用（不然挂载方会把在位快照/块发出去）。 */
        for (k = 0u; k < pc; k++) {
            uint64_t c = (uint64_t)p + (uint64_t)k;

            if (c >= (uint64_t)cc || ub_src_bit(s, c) == 0u || s->err != 0) {
                return STFS_ERR_NOT_SUPPORTED;
            }
        }
        for (ci = 0u; ci < n; ci++) {
            const uint8_t *cb = NULL;
            uint32_t cl = 0u;
            uint32_t k3;

            rc = ub_chunk_load(ctx, s, ci, &cb, &cl);
            if (rc != STFS_OK) {
                return STFS_ERR_NOT_SUPPORTED;
            }
            s->cache_valid = 0;   /* obj_scratch 已被这次直读覆盖 ⇒ 懒装块缓存作废（否则读到别的块） */
            for (k3 = 0u; k3 < s->tab[ci].clusters; k3++) {
                uint64_t c = (uint64_t)s->tab[ci].cluster + (uint64_t)k3;

                if (ub_src_bit(s, c) == 0u || s->err != 0) {
                    return STFS_ERR_NOT_SUPPORTED;
                }
            }
        }
        return STFS_OK;
    }
#endif
}

static uint64_t ub_mk_tok(const ub_src_t *s, uint64_t c)
{
    if (s->mode == 0u) {
        return UB_TOK(c);
    }
    {
        uint64_t cb = (uint64_t)s->chunk_bytes * 8u;
        uint32_t ci = (uint32_t)(c / cb);
        uint64_t bit = c - (uint64_t)ci * cb;

        return UB_TOK_CH(ci, bit);
    }
}

static stfs_status_t ub_walk_page(stfs_meta_context_t *ctx, uint64_t cursor,
                                  stfs_meta_used_extent_ex_fn fn, void *cookie,
                                  uint32_t max_extents,
                                  stfs_meta_used_extent_stats_t *out,
                                  uint64_t *out_next)
{
    ub_src_t s;
    uint32_t emitted = 0u;
    uint64_t c;
    uint64_t run_start = 0u;
    int in_run = 0;
    int resume = (cursor != 0u) ? 1 : 0;
    uint64_t c0 = 0u;
    stfs_status_t rc;
    stfs_meta_used_extent_owner_t ow;

    rc = ub_src_load(ctx, &s, resume ? 0 : 1);
    if (rc != STFS_OK) {
        if (cursor == 0u) {
            return STFS_ERR_NOT_SUPPORTED;              /* 没快照/不可信 ⇒ 调用方回退慢路径 */
        }
        return STFS_ERR_CORRUPT;                        /* 页间快照失效：如实报（不猜续扫点） */
    }
    if (resume) {
        /* 令牌 = 续扫位置（inline：全局位偏移 c；chunked：分块号 + 块内位偏移），直接从那儿起扫。 */
        if (UB_PHASE(cursor) != UB_WALK_FAST_PHASE) {
            return STFS_ERR_INVALID_ARG;
        }
        if (UB_IS_CH(cursor) != (s.mode != 0u)) {
            return STFS_ERR_CORRUPT;                    /* 令牌布局 ≠ 在位快照布局（换代/伪造） */
        }
        if (s.mode == 0u) {
            c0 = UB_OFF(cursor);
            if (c0 > (uint64_t)s.cc) {
                return STFS_ERR_INVALID_ARG;
            }
        } else {
            uint32_t ci = UB_CH(cursor);
            uint64_t bit = UB_OFF(cursor);
            uint64_t cb = (uint64_t)s.chunk_bytes * 8u;

            if (ci >= s.nchunks || cb == 0u || bit >= cb) {
                return STFS_ERR_INVALID_ARG;
            }
            c0 = (uint64_t)ci * cb + bit;
            if (c0 > (uint64_t)s.cc) {
                return STFS_ERR_INVALID_ARG;
            }
        }
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    *out_next = 0u;
    memset(&ow, 0, sizeof(ow));
    ow.struct_size = (uint32_t)sizeof(ow);
    ow.kind = (uint32_t)STFS_META_USED_SUBJECT_OBJECT;  /* 05 映射 → STFS_ALLOC_KIND_USED */
    c = c0;
    while (c < (uint64_t)s.cc) {
        if (in_run == 0) {
            while (c < (uint64_t)s.cc && ub_src_bit(&s, c) == 0u) {
                if (s.err != 0) { break; }
                c++;
            }
            if (s.err != 0) { break; }
            if (c >= (uint64_t)s.cc) {
                break;
            }
            run_start = c;
            in_run = 1;
            /* 页满：**在扫这段 run 之前**就交出续扫令牌（不读下一段、不白扫） */
            if (max_extents != 0u && emitted >= max_extents) {
                *out_next = ub_mk_tok(&s, run_start);
                return STFS_OK;
            }
        }
        while (c < (uint64_t)s.cc && ub_src_bit(&s, c) != 0u) {
            if (s.err != 0) { break; }
            c++;
        }
        if (s.err != 0) {
            return (resume == 0 && emitted == 0u) ? STFS_ERR_NOT_SUPPORTED : STFS_ERR_CORRUPT;
        }
        rc = fn(cookie, (stfs_cluster_t)run_start, (uint32_t)(c - run_start), &ow);
        if (rc != STFS_OK) {
            *out_next = ub_mk_tok(&s, run_start);        /* 本 run 没发出去 ⇒ 下次从它重来 */
            return rc;                                  /* 页满(BUFFER_TOO_SMALL) / 真错误 */
        }
        emitted++;
        out->extents++;
        out->clusters += (uint64_t)(c - run_start);
        in_run = 0;
    }
    if (s.err != 0) {
        return (resume == 0 && emitted == 0u) ? STFS_ERR_NOT_SUPPORTED : STFS_ERR_CORRUPT;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_alloc_walk_ex_fast(stfs_handle_t volume, uint64_t cursor,
                                           stfs_meta_used_extent_ex_fn fn, void *cookie,
                                           uint32_t max_extents,
                                           stfs_meta_used_extent_stats_t *out,
                                           uint64_t *out_next_cursor)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (fn == NULL || out == NULL || out_next_cursor == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < (uint32_t)sizeof(*out)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    if (cursor == 0u || UB_PHASE(cursor) == UB_WALK_FAST_PHASE) {
        rc = ub_walk_page(ctx, cursor, fn, cookie, max_extents, out, out_next_cursor);
        if (rc != STFS_ERR_NOT_SUPPORTED) {
            return rc;
        }
        if (cursor != 0u) {
            return STFS_ERR_INVALID_ARG;                 /* 慢路径不产相位 6 令牌 */
        }
    }
    return stfs_meta_alloc_walk_ex(volume, cursor, fn, cookie, max_extents, out,
                                   out_next_cursor);
}
