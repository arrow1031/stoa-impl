/*
 * test_compress.c — 40 · ★task-227 + ★task-236a + ★task-245：map3（v4 压缩映射）读/移交/改写/截断/extent/
 *   PACK 成员移植 / map3 的 pack 收纳 / map3 的 clone（快照+COW 克隆 pin）
 *   （独立可执行，由 build.py 附加阶段跑）
 *
 * 钉住：
 *   ① 未批准（approved=0）⇒ NOT_SUPPORTED，原文件一个字节不动；
 *   ② 批准后移交 ⇒ 提交 map3（map_version=3 / map_blk=CKI4 表首簇 / first_blk=0 / block_count=chunk 数）；
 *   ③ 读回内容逐字节 == 原文（含非对齐跨页读、尾段读）；
 *   ④ map3 截断（布局 B：20000 B）⇒ 成功、内容一致、旧 map3 的 data/table 段均被释放（逐段观测）；
 *   ⑤ 再移交 + map3 extent_query：每逻辑页一段 DATA，byte_length=逻辑页字节（4096/尾页 3616），
 *      first_cluster/cluster_count 落在 data run 内；分页游标/max_entries/start_offset/尾 0 语义；
 *   ⑥ map3 改写（5000..5300 跨页覆盖、布局 B）⇒ 成功、内容一致、旧 map3 data/table 段均被释放；
 *   ⑦ PACK 成员移交 map3 ⇒ 成功、内容一致；邻居成员被撤离 pack（解散成 BLOCK）；旧包经冷却面归还；
 *      已是 map3 再移交 ⇒ NOT_SUPPORTED（判据：CHUNK 源拒，不做就地重压）；
 *   ⑧ map3 → 载荷内（截断到 ≤1992 B 的布局 A）⇒ 成功、内容一致、头为内联档（first_blk=0/map_version=0）；
 *   ⑨ 重挂载后 map3 仍读得出；表被改一字节 ⇒ 读拒绝且 extent_query 拒绝（整表 CRC 不配）；
 *   ⑩ map3 的 pack 收纳：两个 map3 文件（5000/6000 B）被收进同一 pack（PACK 成员档/读回一致），
 *      旧 map3 的 data/table 段提交后逐段释放；
 *   ⑪ map3 的 clone：启用引用计数 → 快照 + COW 克隆都把 map3 的 data/table 段各 pin 一条边
 *      （refs 1→2→3）；活体改写只减活边（refs→2，旧段不释放）；销毁克隆（→1）/销毁快照（→0）
 *      两段才真释放；refcount_check 绿、UNDERFLOW 0。
 *
 * 变异负对照（见 file.c 顶部；测试构建 -D 置 1 时本用例必红）：
 *   STFS_FCM_MUT_PAGE_AVAIL       map3 源 avail 按 4 KiB 页边界截断 ⇒ ④/⑥/⑧ 必红
 *   STFS_FCM_MUT_SKIP_OLD_RELEASE 不释放旧 map3 段 ⇒ ④/⑥/⑧ 的释放判据必红
 *   STFS_FCM_MUT_EXTENT_CLU_BYTES byte_length 按簇大小报 ⇒ ⑤ 的页语义判据必红
 *   STFS_FCM_MUT_SKIP_PACK_EVICT  不移交撤出重建 ⇒ ⑦ 的邻居/冷却判据必红
 * ★task-245 变异负对照（定义在 map3_internal.h；-D 置 1 时本用例必红）：
 *   STFS_FCM_MUT_WALK_SKIP_CHUNK        walker 不报 map3 段 ⇒ ⑪ 的 refs 1→2→3 判据必红
 *   STFS_FCM_MUT_PACK_REFUSE_CHUNK      pack 收纳候选排除 map3 ⇒ ⑩ 的收纳判据必红
 *   STFS_FCM_MUT_PACK_SKIP_CHUNK_RELEASE 收纳换版提交后不释放旧 map3 段 ⇒ ⑩ 的释放判据必红
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "meta.h"
#include "meta_internal.h"
#include "stfs_meta_layout.h"
#include "storage.h"
#include "safepath.h"
#include "test_device.h"
#include "chunk_write_internal.h"
#include "chunk_handoff_internal.h"
#include "lz4_block_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LV_CLUSTER_SIZE 4096u
#define LV_SECTORS      ((uint64_t)256u * 1024u * 1024u / 512u)
#define LV_STAGE_BYTES  STFS_META_STAGE_BYTES(LV_CLUSTER_SIZE - 8u)
#define LV_SCRATCH_BYTES STFS_META_OBJ_SCRATCH_BYTES(LV_CLUSTER_SIZE - 8u)
#define LV_BMP_SLOTS    8u

typedef struct lv_alloc {
    stfs_cluster_t next;
    stfs_cluster_t limit;
    uint64_t used_bytes;
} lv_alloc_t;

typedef struct lv_vol {
    tdev_t dev;
    uint8_t *image;
    uint8_t *stage;
    uint8_t *scratch;
    uint8_t *st_scratch;
    uint8_t *bmp;
    uint8_t *pack_img;
    lv_alloc_t alloc;
    stfs_meta_context_t mctx;
    int open;
} lv_vol_t;

static int g_checks = 0;
static int g_fails = 0;

#define LV_CHECK(cond, msg)                                                    \
    do {                                                                       \
        g_checks += 1;                                                         \
        if (!(cond)) { printf("  FAIL line %d: %s\n", __LINE__, (msg)); g_fails += 1; } \
    } while (0)

/* 回收观测面：记录每一次 host.free_clusters(cluster,count)（逐段判据：旧 map3 段真的还了）。 */
static stfs_cluster_t g_free_first[512];
static uint32_t g_free_count[512];
static uint32_t g_free_n = 0u;

static void lv_free_reset(void)
{
    g_free_n = 0u;
}

static int lv_freed_has(stfs_cluster_t first, uint32_t count)
{
    uint32_t i;

    for (i = 0u; i < g_free_n; i++) {
        if (g_free_first[i] == first && g_free_count[i] == count) { return 1; }
    }
    return 0;
}

/* H-33⑦：簇是否落在任一已记录 free 区间内（释放段可能合并/拆分）。 */
static int lv_freed_has_cluster(stfs_cluster_t c)
{
    uint32_t i;

    for (i = 0u; i < g_free_n; i++) {
        if (c >= g_free_first[i] && c < (stfs_cluster_t)(g_free_first[i] + g_free_count[i])) {
            return 1;
        }
    }
    return 0;
}

/* H-33⑦：提交组屏障注入（与 test_main 的 t_barrier 同口径：一次性失败；默认无屏障）。 */
static uint32_t g_lv_bar_calls = 0u;
static stfs_status_t g_lv_bar_next_rc = STFS_OK;

static stfs_status_t lv_barrier_cb(void *cookie, uint32_t sync, uint32_t timeout_ms)
{
    (void)cookie;
    (void)sync;
    (void)timeout_ms;
    g_lv_bar_calls += 1u;
    if (g_lv_bar_next_rc != STFS_OK) {
        stfs_status_t rc = g_lv_bar_next_rc;

        g_lv_bar_next_rc = STFS_OK;
        return rc;
    }
    return STFS_OK;
}

static void lv_barrier_arm(lv_vol_t *v)
{
    v->mctx.storage.host.struct_size = (uint32_t)sizeof(stfs_st_host_fns_t);
    v->mctx.storage.host.cookie = v;
    v->mctx.storage.host.barrier = lv_barrier_cb;
}

/* 冷却面（5-γ）观测：PACK 成员撤出重建之后旧包经 host.release_cooled 交出。 */
static uint32_t g_cool_calls = 0u;
static stfs_cluster_t g_cool_last_cluster = 0u;
static uint32_t g_cool_last_count = 0u;
static uint32_t g_cool_last_kind = 0u;

static stfs_status_t lv_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                        stfs_cluster_t *out_cluster)
{
    lv_alloc_t *a = (lv_alloc_t *)cookie;
    (void)purpose;
    if (count == 0u || (uint64_t)a->next + count > a->limit) { return STFS_ERR_NO_SPACE; }
    *out_cluster = a->next;
    a->next = (stfs_cluster_t)(a->next + count);
    a->used_bytes += (uint64_t)count * LV_CLUSTER_SIZE;
    return STFS_OK;
}

static stfs_status_t lv_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    (void)cookie;
    if (g_free_n < 512u) {
        g_free_first[g_free_n] = cluster;
        g_free_count[g_free_n] = count;
        g_free_n += 1u;
    }
    return STFS_OK;
}

static stfs_status_t lv_release_cooled(void *cookie, stfs_cluster_t cluster, uint32_t count,
                                       uint64_t file_id, uint32_t kind,
                                       const stfs_meta_cooling_gate_t *gate,
                                       uint8_t *out_reusable)
{
    (void)file_id;
    (void)gate;
    g_cool_calls += 1u;
    g_cool_last_cluster = cluster;
    g_cool_last_count = count;
    g_cool_last_kind = kind;
    if (out_reusable == NULL) { return STFS_ERR_INVALID_ARG; }
    *out_reusable = 1u;
    return lv_free_clusters(cookie, cluster, count);
}

static stfs_status_t lv_space_used(void *cookie, uint64_t *out_used, uint64_t *out_emergency)
{
    lv_alloc_t *a = (lv_alloc_t *)cookie;
    *out_used = a->used_bytes;
    *out_emergency = 0u;
    return STFS_OK;
}

static int64_t lv_now_ns(void *cookie)
{
    (void)cookie;
    return 1700000000000000000LL;
}

static int lv_share(lv_vol_t *v, uint8_t *image)
{
    memset(v, 0, sizeof(*v));
    v->image = image;
    v->stage = (uint8_t *)malloc(LV_STAGE_BYTES);
    v->scratch = (uint8_t *)malloc(LV_SCRATCH_BYTES);
    v->st_scratch = (uint8_t *)malloc(LV_CLUSTER_SIZE);
    v->bmp = (uint8_t *)malloc(LV_BMP_SLOTS * 1024u);
    v->pack_img = (uint8_t *)malloc((size_t)STFS_META_PACK_SPACE_BYTES(LV_CLUSTER_SIZE - 8u));
    if (v->stage == NULL || v->scratch == NULL || v->st_scratch == NULL || v->bmp == NULL ||
        v->pack_img == NULL) { return 0; }
    tdev_init(&v->dev, v->image, LV_SECTORS);
    return 1;
}

static void lv_free(lv_vol_t *v)
{
    tdev_release(&v->dev);
    free(v->stage); free(v->scratch); free(v->st_scratch); free(v->bmp); free(v->pack_img);
    memset(v, 0, sizeof(*v));
}

static void lv_bind(lv_vol_t *v)
{
    stfs_safepath_v1_t sp;

    memset(&v->mctx, 0, sizeof(v->mctx));
    v->mctx.struct_size = (uint32_t)sizeof(v->mctx);
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    (void)stfs_sp_get_safepath_v1(&sp);
    v->mctx.safepath = sp;
    v->mctx.storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    v->mctx.storage.safe.device = (stfs_handle_t)(uintptr_t)&v->dev;
    v->mctx.storage.safe.cluster_size = LV_CLUSTER_SIZE;
    v->mctx.storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    v->mctx.storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    v->mctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->mctx.storage.cluster_scratch = v->st_scratch;
    v->mctx.storage.cluster_scratch_bytes = LV_CLUSTER_SIZE;
    v->mctx.storage.cache_memory = v->bmp;
    v->mctx.storage.cache_slots = LV_BMP_SLOTS;
    v->mctx.storage.cache_bytes =
        (uint32_t)((uint64_t)LV_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->mctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->mctx.storage.geometry.cluster_size = LV_CLUSTER_SIZE;
    v->mctx.stage_memory = v->stage;
    v->mctx.stage_bytes = LV_STAGE_BYTES;
    v->mctx.obj_scratch = v->scratch;
    v->mctx.obj_scratch_bytes = LV_SCRATCH_BYTES;
    v->mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    v->mctx.host.cookie = &v->alloc;
    v->mctx.host.alloc_clusters = lv_alloc_clusters;
    v->mctx.host.free_clusters = lv_free_clusters;
    v->mctx.host.now_ns = lv_now_ns;
    v->mctx.host.space_used = lv_space_used;
    v->mctx.host.release_cooled = lv_release_cooled;   /* 5-γ：PACK 归还只走冷却面 */
}

static void lv_alloc_bounds(lv_vol_t *v)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint32_t i;

    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (stfs_st_geometry_default(LV_SECTORS, LV_CLUSTER_SIZE, &geo) != STFS_OK) { v->alloc.limit = 1u; return; }
    for (i = 0u; i < geo.segment_count; i++) {
        clusters += geo.segments[i].sectors / (LV_CLUSTER_SIZE / 512u);
    }
    v->alloc.next = 1u;
    v->alloc.limit = (stfs_cluster_t)clusters;
}

static stfs_status_t lv_open(lv_vol_t *v, uint32_t meta_flags, uint64_t hint)
{
    stfs_volume_open_options_t opts;
    stfs_volume_info_t info;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_status_t rc;

    v->mctx.flags = meta_flags;
    v->mctx.storage.flags = 0u;
    v->mctx.pack_scratch = v->pack_img;
    v->mctx.pack_scratch_bytes = (uint32_t)STFS_META_PACK_SPACE_BYTES(LV_CLUSTER_SIZE - 8u);
    if (v->alloc.limit == 0u) { lv_alloc_bounds(v); }
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "compress-test";
    opts.flags = 0u;
    opts.cluster_size = LV_CLUSTER_SIZE;
    opts.lease_owner_hint = hint;
    memset(&info, 0, sizeof(info));
    rc = stfs_meta_volume_open(&v->mctx, &opts, &vol, &info);
    if (rc == STFS_OK) { v->open = 1; }
    return rc;
}

static void lv_close(lv_vol_t *v)
{
    if (v->open != 0) {
        (void)stfs_meta_volume_close((stfs_handle_t)(uintptr_t)&v->mctx);
        v->open = 0;
    }
}

/* ---- 测试侧小工具（与实现互校，不自己解释盘上布局） ---------------------------- */

static stfs_status_t read_head(stfs_handle_t volume, stfs_handle_t fh, stfs_meta_file_head_t *out)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(fh, volume);
    uint8_t hbuf[STFS_META_FILE_PAYLOAD_BYTES];
    uint32_t hgot = 0u;
    stfs_status_t rc;

    if (slot == NULL) { return STFS_ERR_INVALID_HANDLE; }
    memset(hbuf, 0, sizeof(hbuf));
    rc = stfs_meta_subject_read(volume, &slot->subject, hbuf, (uint32_t)sizeof(hbuf), &hgot, NULL);
    if (rc != STFS_OK) { return rc; }
    return stfs_meta_filehead_validate(hbuf, hgot, out);
}

static stfs_status_t read_range(stfs_handle_t vol, stfs_handle_t fh, uint64_t off,
                                uint32_t want, uint8_t *buf, uint64_t *got)
{
    stfs_read_options_t ro;
    stfs_read_result_t rr;
    stfs_buffer_segment_t s;
    stfs_status_t rc;

    memset(&ro, 0, sizeof(ro));
    ro.struct_size = (uint32_t)sizeof(ro);
    ro.handle = fh;
    ro.offset = off;
    ro.base = buf;
    ro.segment_count = 1u;
    ro.verify = 0u;
    ro.allow_partial = 0u;
    ro.bypass_cache = 0u;
    s.offset = 0u;
    s.length = (uint64_t)want;
    ro.segments = &s;
    memset(&rr, 0, sizeof(rr));
    rr.struct_size = (uint32_t)sizeof(rr);
    rc = stfs_meta_file_read(vol, &ro, &rr);
    if (got != NULL) { *got = rr.bytes_read; }
    return rc;
}

/* 压缩共享缓冲（测试全局；全流程复用同一组缓冲）。 */
static uint8_t *g_dbuf = NULL;
static uint8_t *g_tbuf = NULL;
static uint8_t *g_scr = NULL;
static uint8_t *g_pbuf = NULL;
static void    *g_lz4ws = NULL;
static uint32_t g_dcap = 0u;
static uint32_t g_tcap = 0u;

static stfs_status_t write_range(stfs_handle_t vol, stfs_handle_t fh, uint64_t off,
                                 uint32_t len, const uint8_t *buf, uint64_t *written)
{
    stfs_write_options_t wo;
    stfs_write_result_t wr;
    stfs_buffer_segment_t s;
    stfs_status_t rc;

    memset(&wo, 0, sizeof(wo));
    wo.struct_size = (uint32_t)sizeof(wo);
    wo.handle = fh;
    wo.offset = off;
    wo.base = (uint8_t *)buf;
    wo.segment_count = 1u;
    wo.segments = &s;
    s.offset = 0u;
    s.length = (uint64_t)len;
    memset(&wr, 0, sizeof(wr));
    wr.struct_size = (uint32_t)sizeof(wr);
    rc = stfs_meta_file_write(vol, &wo, &wr);
    if (written != NULL) { *written = wr.bytes_written; }
    return rc;
}

/*
 * 预压缩取源哈希 + 封批准记录 + 组装 handoff io（与 chunk_write 唯一实现同口径）。
 * 返回 1 = 可移交（stfs_cw_compress 产块成功）；0 = SKIP/失败。
 */
static int make_approval(const uint8_t *data, uint32_t len, stfs_ch_approval_t *ap,
                         stfs_meta_compress_req_t *creq, stfs_meta_compress_io_t *cio)
{
    stfs_cw_options_t cw;
    stfs_cw_io_t cwio;
    stfs_cw_result_t cwr;
    int32_t irc;

    memset(&cw, 0, sizeof(cw));
    cw.struct_size = (uint32_t)sizeof(cw);
    cw.chunk_pages = 4u;
    cw.min_saving_permille = 250u;
    cw.data_first_cluster = 0u;
    cw.flags = 0u;
    memset(&cwio, 0, sizeof(cwio));
    cwio.data_out = g_dbuf; cwio.data_cap = g_dcap;
    cwio.table_out = g_tbuf; cwio.table_cap = g_tcap;
    cwio.scratch = g_scr; cwio.scratch_cap = (uint32_t)STFS_CW_SCRATCH_BYTES;
    cwio.page_buf = g_pbuf; cwio.page_buf_cap = (uint32_t)STFS_CW_PAGE_BYTES;
    cwio.lz4_workspace = g_lz4ws; cwio.lz4_workspace_bytes = (uint32_t)STFS_LZ4_WORKSPACE_BYTES;
    memset(&cwr, 0, sizeof(cwr));
    irc = stfs_cw_compress(data, len, &cw, &cwio, &cwr);
    if (irc != STFS_CW_OK) { return 0; }

    memset(ap, 0, sizeof(*ap));
    ap->job_id = 0x1122334455667788ull;
    ap->src_size = len;
    ap->src_crc32c = cwr.source_crc32c;
    ap->src_fnv1a = cwr.source_fnv1a;
    ap->approver_id = 7u;
    ap->approved_at_ms = 1700000000000ull;
    ap->approved = 1u;
    stfs_ch_approval_seal(ap);
    memset(creq, 0, sizeof(*creq));
    creq->struct_size = (uint32_t)sizeof(*creq);
    creq->chunk_pages = 4u;
    creq->min_saving_permille = 250u;
    creq->approved = 1u;
    creq->job_id = ap->job_id;
    creq->approver_id = ap->approver_id;
    creq->record_crc32c = ap->record_crc32c;
    creq->approved_at_ms = ap->approved_at_ms;
    memset(cio, 0, sizeof(*cio));
    cio->struct_size = (uint32_t)sizeof(*cio);
    cio->src = (uint8_t *)data; cio->src_cap = len;
    cio->data = g_dbuf; cio->data_cap = g_dcap;
    cio->table = g_tbuf; cio->table_cap = g_tcap;
    cio->scratch = g_scr; cio->scratch_cap = (uint32_t)STFS_CW_SCRATCH_BYTES;
    cio->page_buf = g_pbuf; cio->page_buf_cap = (uint32_t)STFS_CW_PAGE_BYTES;
    cio->lz4_workspace = g_lz4ws; cio->lz4_workspace_bytes = (uint32_t)STFS_LZ4_WORKSPACE_BYTES;
    return 1;
}

/* ==========================================================================
 * H-33⑦（task-25）：map3/compress handoff 在提交组下的 defer / 回滚 / 表满 / snapshot+group。
 *   ① compress handoff 组内成功：新 map3 data/table 段 UNDO_NEW_EXTENT 入组、旧 BLOCK 经 BLOCK_FULL 延迟；
 *      defer 期间零释放；关组成功后旧映射/旧数据才释放，内容一致。
 *   ② compress handoff 组内回滚：屏障失败 ⇒ 归还新 map3 data/table，旧 BLOCK 原样（不释放），头/内容不变。
 *   ③ map3 写入组内 defer（MAP3_OLD）：旧 map3 data/table 延到关组 E 才释放。
 *   ④ map3 表满（63/64）force_sync：precommit est=alloc.total+3 触发关旧组并同步本次写入；
 *      旧 map3 段同步释放，cg_suspend/pending/任务表恢复。
 *   ⑤ snapshot 存在 + 组：create/write 走旧冻结口径（快照存活时旧数据/旧映射保持占用），活动内容正确。
 * ========================================================================== */
static void test_compress_group_cases(void)
{
    uint8_t *image = (uint8_t *)calloc((size_t)LV_SECTORS, 512u);
    static lv_vol_t b;
    static stfs_meta_handle_slot_t slots[8];
    static uint8_t src[65536], rd[65536], w4[4096], w3[300], w3b[4096];
    static uint8_t sn[4096];
    stfs_meta_format_request_t req;
    stfs_handle_t vol, fh = STFS_HANDLE_INVALID, fh2 = STFS_HANDLE_INVALID;
    stfs_file_open_options_t fo;
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_file_head_t h2;
    stfs_ch_approval_t ap;
    stfs_meta_compress_req_t creq;
    stfs_meta_compress_io_t cio;
    stfs_meta_compress_result_t cout;
    stfs_snapshot_id_t snap = 0u;
    stfs_meta_snapshot_result_t sres;
    uint64_t got = 0u, fwritten = 0u;
    uint32_t i, t;
    stfs_cluster_t old_first = 0u, old_map = 0u, d_first = 0u, t_first = 0u;
    uint32_t old_blocks = 0u;
    stfs_status_t rc;
    static const char pat[] = "STFS H-33 group compress map3 handoff line 0123456789 ABCDEFGHIJKLMNOPQRSTUVWXYZ\n";

    if (image == NULL) { LV_CHECK(0, "grp：夹具分配"); return; }
    for (i = 0u; i < 65536u; i++) { src[i] = (uint8_t)pat[i % (uint32_t)(sizeof(pat) - 1u)]; }
    for (i = 0u; i < 4096u; i++) { w4[i] = (uint8_t)(src[i] ^ 0x33u); sn[i] = (uint8_t)(0x5Au + (i % 17u)); }
    for (i = 0u; i < 300u; i++) { w3[i] = (uint8_t)(src[5000u + i] ^ 0x5Au); }
    for (i = 0u; i < 4096u; i++) { w3b[i] = (uint8_t)(0x91u + (i % 29u)); }

    lv_share(&b, image);
    lv_bind(&b);
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = LV_CLUSTER_SIZE;
    req.root_log_cluster = 40u;
    req.checkpoint_cluster = 41u;
    req.crossfile_start_cluster = 100u;
    req.crossfile_clusters = 64u;
    for (i = 0u; i < 16u; i++) { req.uuid[i] = (uint8_t)(0x40u + i); req.fs_type_guid[i] = (uint8_t)(0xC0u + i); }
    memcpy(req.label, "GRPCOMP", sizeof("GRPCOMP"));
    rc = stfs_meta_ledger_format(&b.mctx, &req, NULL);
    LV_CHECK(rc == STFS_OK, "grp：格式化成功");
    rc = lv_open(&b, STFS_META_OPEN_INIT_TABLES, 0x1111222233334444ull);
    LV_CHECK(rc == STFS_OK, "grp：挂载成功");
    b.mctx.pack_scratch = NULL;
    b.mctx.pack_scratch_bytes = 0u;
    vol = (stfs_handle_t)(uintptr_t)&b.mctx;
    stfs_meta_slots_attach(&b.mctx, slots, 8u);
    ci = stfs_meta_ctx_i(&b.mctx);
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;

    /* ① compress handoff 组内成功（defer） */
    fo.dir = vol; fo.component = "cg1";
    rc = stfs_meta_file_open(vol, &fo, &fh, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "grp1：建 cg1");
    rc = write_range(vol, fh, 0u, 65536u, src, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == 65536u, "grp1：写 64KiB 基线");
    LV_CHECK(read_head(vol, fh, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK, "grp1：基线为 BLOCK");
    old_first = h2.first_blk; old_map = h2.map_blk; old_blocks = h2.block_count;
    LV_CHECK(old_first != 0u && old_map != 0u && old_blocks > 0u, "grp1：基线头夹具");
    LV_CHECK(stfs_meta_commit_group_config(vol, 8u, 0u) == STFS_OK, "grp1：组宽 8");
    lv_free_reset();
    LV_CHECK(make_approval(src, 65536u, &ap, &creq, &cio) == 1, "grp1：源哈希/批准封口");
    memset(&cout, 0, sizeof(cout)); cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, fh, &creq, &cio, &cout);
    LV_CHECK(rc == STFS_OK && cout.status == 0u, "grp1：组内 compress handoff 成功（defer）");
    LV_CHECK(stfs_meta_commit_group_pending(vol) > 0u, "grp1：handoff 后 pending>0");
    LV_CHECK(ci->cg_rel_n == 3u && ci->cg_rel_overflow == 0u,
             "grp1：UNDO_NEW_EXTENT×2 + 旧 BLOCK_FULL 共 3 条入组");
    /* 读内存头必须用 subject_read_core：公共读入口会先 retire 挂起组（H-01/W1B），
     * 那会把 defer 状态提前落盘，测不到 defer。 */
    {
        static uint8_t hbuf[STFS_META_FILE_PAYLOAD_BYTES];
        stfs_meta_handle_slot_t *s1 = stfs_meta_slot_of(fh, vol);
        uint32_t hgot = 0u;

        memset(hbuf, 0, sizeof(hbuf));
        LV_CHECK(s1 != NULL, "grp1：取 cg1 槽");
        LV_CHECK(stfs_meta_subject_read_core(vol, &s1->subject, hbuf, sizeof(hbuf), &hgot, NULL) == STFS_OK &&
                 stfs_meta_filehead_validate(hbuf, hgot, &h2) == STFS_OK,
                 "grp1：关闭前读内存头（不 retire）");
    }
    LV_CHECK(h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK &&
             h2.map_blk == (stfs_cluster_t)cout.table_first_cluster && h2.first_blk == 0u,
             "grp1：defer 后内存头已是 map3 新形制");
    LV_CHECK(stfs_meta_commit_group_pending(vol) > 0u && ci->cg_rel_n == 3u,
             "grp1：读内存头不 retire 挂起组（pending/任务表原样）");
    LV_CHECK(g_free_n == 0u && !lv_freed_has_cluster(old_first) && !lv_freed_has_cluster(old_map),
             "grp1：defer 期间零释放（旧 BLOCK 数据/映射段延迟到关组 E）");
    LV_CHECK(stfs_meta_commit_group_close(vol) == STFS_OK, "grp1：组正常关闭");
    LV_CHECK(stfs_meta_commit_group_pending(vol) == 0u && ci->cg_rel_n == 0u &&
             ci->cg_rel_overflow == 0u, "grp1：关组后 pending/任务表清零");
    LV_CHECK(lv_freed_has_cluster(old_first) && lv_freed_has_cluster(old_map),
             "grp1：关组 E 后旧 BLOCK 数据/映射段释放");
    memset(rd, 0, sizeof(rd));
    rc = read_range(vol, fh, 0u, 65536u, rd, &got);
    LV_CHECK(rc == STFS_OK && got == 65536u && memcmp(rd, src, 65536u) == 0,
             "grp1：关组后内容仍一致");
    LV_CHECK(stfs_meta_file_close(fh) == STFS_OK, "grp1：关 cg1");
    fh = STFS_HANDLE_INVALID;

    /* ② compress handoff 组内回滚（屏障失败） */
    LV_CHECK(stfs_meta_commit_group_config(vol, 1u, 0u) == STFS_OK, "grp2：先恢复组宽 1");
    fo.component = "cg2";
    rc = stfs_meta_file_open(vol, &fo, &fh, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "grp2：建 cg2");
    rc = write_range(vol, fh, 0u, 65536u, src, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == 65536u, "grp2：写 64KiB 基线");
    LV_CHECK(read_head(vol, fh, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK, "grp2：基线为 BLOCK");
    old_first = h2.first_blk; old_map = h2.map_blk; old_blocks = h2.block_count;
    LV_CHECK(stfs_meta_commit_group_config(vol, 8u, 0u) == STFS_OK, "grp2：组宽 8");
    lv_free_reset();
    LV_CHECK(make_approval(src, 65536u, &ap, &creq, &cio) == 1, "grp2：源哈希/批准封口");
    memset(&cout, 0, sizeof(cout)); cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, fh, &creq, &cio, &cout);
    LV_CHECK(rc == STFS_OK && cout.status == 0u && stfs_meta_commit_group_pending(vol) > 0u &&
             ci->cg_rel_n == 3u, "grp2：handoff 成功入组（3 条任务）");
    d_first = (stfs_cluster_t)cout.data_first_cluster;
    t_first = (stfs_cluster_t)cout.table_first_cluster;
    lv_barrier_arm(&b);
    g_lv_bar_calls = 0u;
    g_lv_bar_next_rc = STFS_ERR_TIMEOUT;
    rc = stfs_meta_commit_group_close(vol);
    LV_CHECK(rc == STFS_ERR_TIMEOUT, "grp2：组屏障失败 ⇒ TIMEOUT（整组回滚）");
    g_lv_bar_next_rc = STFS_OK;
    LV_CHECK(stfs_meta_commit_group_pending(vol) == 0u && ci->cg_rel_n == 0u &&
             ci->cg_suspend == 0u && ci->cg_rel_overflow == 0u,
             "grp2：回滚清空 pending/任务表并恢复 cg_suspend");
    LV_CHECK(lv_freed_has_cluster(d_first) && lv_freed_has_cluster(t_first),
             "grp2：回滚执行 UNDO_NEW_EXTENT 归还新 map3 data/table 段");
    LV_CHECK(!lv_freed_has_cluster(old_first) && !lv_freed_has_cluster(old_map),
             "grp2：回滚不释放旧 BLOCK 段（盘上 base 仍引用）");
    LV_CHECK(read_head(vol, fh, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK &&
             h2.map_blk == old_map && h2.first_blk == old_first && h2.block_count == old_blocks,
             "grp2：回滚后头恢复为旧 BLOCK");
    memset(rd, 0, sizeof(rd));
    rc = read_range(vol, fh, 0u, 65536u, rd, &got);
    LV_CHECK(rc == STFS_OK && got == 65536u && memcmp(rd, src, 65536u) == 0,
             "grp2：回滚后旧 64KiB 内容逐字节原样");
    LV_CHECK(stfs_meta_file_close(fh) == STFS_OK, "grp2：关 cg2");
    fh = STFS_HANDLE_INVALID;

    /* ③ map3 写入组内 defer（MAP3_OLD 延到关组 E） */
    LV_CHECK(stfs_meta_commit_group_config(vol, 1u, 0u) == STFS_OK, "grp3：先恢复组宽 1");
    fo.component = "m3d";
    rc = stfs_meta_file_open(vol, &fo, &fh, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "grp3：建 m3d");
    rc = write_range(vol, fh, 0u, 65536u, src, &fwritten);
    LV_CHECK(rc == STFS_OK, "grp3：写 64KiB 基线");
    LV_CHECK(stfs_meta_commit_group_config(vol, 8u, 0u) == STFS_OK, "grp3：组宽 8");
    LV_CHECK(make_approval(src, 65536u, &ap, &creq, &cio) == 1, "grp3：源哈希/批准封口");
    memset(&cout, 0, sizeof(cout)); cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, fh, &creq, &cio, &cout);
    LV_CHECK(rc == STFS_OK && cout.status == 0u && ci->cg_rel_n == 3u, "grp3：组内移交 map3");
    d_first = (stfs_cluster_t)cout.data_first_cluster;
    t_first = (stfs_cluster_t)cout.table_first_cluster;
    lv_free_reset();
    rc = write_range(vol, fh, 5000u, 300u, w3, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == 300u, "grp3：组内改写 map3（5000..5300）");
    LV_CHECK(stfs_meta_commit_group_pending(vol) > 0u && ci->cg_rel_n > 3u &&
             ci->cg_rel_overflow == 0u, "grp3：改写进入同一 pending 组（任务增加）");
    LV_CHECK(!lv_freed_has_cluster(d_first) && !lv_freed_has_cluster(t_first),
             "grp3：defer 期间旧 map3 data/table 段未释放（MAP3_OLD 入组）");
    memcpy(src + 5000u, w3, 300u);
    LV_CHECK(stfs_meta_commit_group_pending(vol) > 0u, "grp3：改写后挂起组仍待落");
    LV_CHECK(stfs_meta_commit_group_close(vol) == STFS_OK, "grp3：组正常关闭");
    memset(rd, 0, sizeof(rd));
    rc = read_range(vol, fh, 0u, 65536u, rd, &got);
    LV_CHECK(rc == STFS_OK && got == 65536u && memcmp(rd, src, 65536u) == 0,
             "grp3：关组后内容一致（新 BLOCK 视图）");
    LV_CHECK(lv_freed_has_cluster(d_first) && lv_freed_has_cluster(t_first),
             "grp3：关组 E 后旧 map3 data/table 段释放");
    LV_CHECK(stfs_meta_commit_group_pending(vol) == 0u && ci->cg_rel_n == 0u &&
             ci->cg_rel_overflow == 0u, "grp3：关组后任务表清零");
    LV_CHECK(stfs_meta_file_close(fh) == STFS_OK, "grp3：关 m3d");
    fh = STFS_HANDLE_INVALID;

    /* ④ map3 表满（63/64）→ precommit force_sync 成功（est=alloc.total+3） */
    LV_CHECK(stfs_meta_commit_group_config(vol, 1u, 0u) == STFS_OK, "grp4：先恢复组宽 1");
    fo.component = "m3f";
    rc = stfs_meta_file_open(vol, &fo, &fh, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "grp4：建 m3f");
    rc = write_range(vol, fh, 0u, 65536u, src, &fwritten);
    LV_CHECK(rc == STFS_OK, "grp4：写 64KiB 基线");
    LV_CHECK(stfs_meta_commit_group_config(vol, 8u, 0u) == STFS_OK, "grp4：组宽 8");
    LV_CHECK(make_approval(src, 65536u, &ap, &creq, &cio) == 1, "grp4：源哈希/批准封口");
    memset(&cout, 0, sizeof(cout)); cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, fh, &creq, &cio, &cout);
    LV_CHECK(rc == STFS_OK && cout.status == 0u && ci->cg_rel_n == 3u, "grp4：组内移交 map3");
    d_first = (stfs_cluster_t)cout.data_first_cluster;
    t_first = (stfs_cluster_t)cout.table_first_cluster;
    for (t = 0u; t < 60u; t++) {
        LV_CHECK(stfs_meta_cg_rel_push(&b.mctx, STFS_META_CG_REL_UNDO_NEW_BLOB, 0u, 1u, 0u, 0u) == STFS_OK,
                 "grp4：填表到 63");
    }
    LV_CHECK(ci->cg_rel_n == 63u && ci->cg_rel_overflow == 0u, "grp4：任务表 63 条（est 将越 64）");
    lv_free_reset();
    for (i = 0u; i < 300u; i++) { w3[i] = (uint8_t)(src[5000u + i] ^ 0x3Cu); }
    rc = write_range(vol, fh, 5000u, 300u, w3, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == 300u, "grp4：表满时改写 map3 触发 force_sync 并成功");
    LV_CHECK(ci->cg_rel_n == 0u && ci->cg_suspend == 0u && ci->cg_rel_overflow == 0u,
             "grp4：force_sync 后任务表清空且 cg_suspend 恢复");
    LV_CHECK(stfs_meta_commit_group_pending(vol) == 0u, "grp4：force_sync 后无残留 pending 组");
    LV_CHECK(lv_freed_has_cluster(d_first) && lv_freed_has_cluster(t_first),
             "grp4：同步改写后旧 map3 data/table 段已释放");
    memcpy(src + 5000u, w3, 300u);
    memset(rd, 0, sizeof(rd));
    rc = read_range(vol, fh, 0u, 65536u, rd, &got);
    LV_CHECK(rc == STFS_OK && got == 65536u && memcmp(rd, src, 65536u) == 0,
             "grp4：表满 force_sync 后内容一致");
    LV_CHECK(stfs_meta_file_close(fh) == STFS_OK, "grp4：关 m3f");
    fh = STFS_HANDLE_INVALID;

    /* ⑤ snapshot 存在 + 提交组：create/write 走旧冻结口径（旧版本保持占用） */
    LV_CHECK(stfs_meta_commit_group_config(vol, 1u, 0u) == STFS_OK, "grp5：组宽 1");
    fo.component = "sgw";
    rc = stfs_meta_file_open(vol, &fo, &fh, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "grp5：建 sgw");
    rc = write_range(vol, fh, 0u, 8192u, src, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == 8192u, "grp5：写 8KiB 基线");
    LV_CHECK(read_head(vol, fh, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK, "grp5：基线 BLOCK");
    old_first = h2.first_blk; old_map = h2.map_blk;
    memset(&sres, 0, sizeof(sres));
    rc = stfs_meta_snapshot_create(vol, "sgsnap", 0u, 0u, 0u, &snap, &sres);
    LV_CHECK(rc == STFS_OK && snap != 0u, "grp5：建快照 sgsnap");
    LV_CHECK(stfs_meta_commit_group_config(vol, 8u, 0u) == STFS_OK, "grp5：组宽 8");
    lv_free_reset();
    rc = write_range(vol, fh, 0u, 4096u, w4, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == 4096u, "grp5：组内写 sgw（快照存在）");
    fo.component = "sgn";
    rc = stfs_meta_file_open(vol, &fo, &fh2, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "grp5：组内建 sgn（快照存在）");
    rc = write_range(vol, fh2, 0u, 4096u, sn, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == 4096u, "grp5：组内写 sgn（快照存在）");
    LV_CHECK(stfs_meta_commit_group_pending(vol) > 0u, "grp5：create/write 进组 pending>0");
    LV_CHECK(stfs_meta_commit_group_close(vol) == STFS_OK, "grp5：组正常关闭（快照存在）");
    LV_CHECK(stfs_meta_commit_group_pending(vol) == 0u && ci->cg_rel_n == 0u &&
             ci->cg_rel_overflow == 0u, "grp5：关组后 pending/任务表清零");
    LV_CHECK(!lv_freed_has_cluster(old_first) && !lv_freed_has_cluster(old_map),
             "grp5：快照存活 ⇒ 旧数据/旧映射冻结保持占用（旧冻结口径）");
    memset(rd, 0, sizeof(rd));
    rc = read_range(vol, fh, 0u, 4096u, rd, &got);
    LV_CHECK(rc == STFS_OK && got == 4096u && memcmp(rd, w4, 4096u) == 0,
             "grp5：sgw 活动内容为组内新写 w4");
    memset(rd, 0, sizeof(rd));
    rc = read_range(vol, fh2, 0u, 4096u, rd, &got);
    LV_CHECK(rc == STFS_OK && got == 4096u && memcmp(rd, sn, 4096u) == 0,
             "grp5：sgn 内容为新写 sn");
    LV_CHECK(stfs_meta_snapshot_destroy(vol, snap) == STFS_OK, "grp5：销毁快照");
    LV_CHECK(stfs_meta_file_close(fh) == STFS_OK, "grp5：关 sgw");
    LV_CHECK(stfs_meta_file_close(fh2) == STFS_OK, "grp5：关 sgn");

    stfs_meta_slots_attach(&b.mctx, NULL, 0u);
    lv_close(&b);
    lv_free(&b);
    free(image);
}

int main(void)
{
    uint8_t *image = (uint8_t *)calloc((size_t)LV_SECTORS, 512u);
    static lv_vol_t a;
    static stfs_meta_handle_slot_t slots[8];
    stfs_meta_format_request_t req;
    stfs_handle_t vol;
    stfs_handle_t fh = STFS_HANDLE_INVALID;
    stfs_handle_t fh2 = STFS_HANDLE_INVALID;
    stfs_handle_t dh = STFS_HANDLE_INVALID;
    stfs_handle_t p1 = STFS_HANDLE_INVALID;
    stfs_handle_t p2 = STFS_HANDLE_INVALID;
    stfs_handle_t pmd = STFS_HANDLE_INVALID;
    stfs_handle_t pm1 = STFS_HANDLE_INVALID;
    stfs_handle_t pm2 = STFS_HANDLE_INVALID;
    stfs_handle_t cl1 = STFS_HANDLE_INVALID;
    stfs_file_open_options_t fo;
    stfs_status_t rc;
    uint32_t i;
    const uint32_t fsz = 65536u;
    const uint32_t p1sz = 5000u;
    const uint32_t p2sz = 6000u;
    uint8_t *src;
    uint8_t *readbuf;
    uint8_t *p1buf;
    uint8_t *p2buf;
    static stfs_meta_refc_entry_t refc_entries[1024];
    uint8_t wbuf[300];
    uint64_t cur = (uint64_t)fsz;
    uint64_t got = 0u;
    uint64_t fwritten = 0u;
    uint32_t dcap;
    uint32_t tcap;
    stfs_ch_approval_t ap;
    stfs_meta_compress_req_t creq;
    stfs_meta_compress_io_t cio;
    stfs_meta_compress_result_t cout;
    stfs_meta_file_head_t h2;
    stfs_extent_query_options_t eq;
    stfs_extent_query_result_t eqr;
    stfs_file_extent_t exts[16];
    uint64_t d0_first;
    uint32_t d0_n;
    uint64_t t0_first;
    uint32_t t0_n;
    uint64_t d1_first;
    uint32_t d1_n;
    uint64_t t1_first;
    uint32_t t1_n;
    uint64_t td_first;
    uint32_t td_n;
    uint64_t tt_first;
    uint32_t tt_n;
    uint64_t e_data_first;
    uint32_t e_data_n;
    uint32_t cool0;
    stfs_cluster_t old_pack;
    stfs_meta_handle_slot_t *dslot;
    stfs_subject_t dsubj;
    uint32_t pk_n;
    uint64_t m1df;
    uint32_t m1dn;
    uint64_t m1tf;
    uint32_t m1tn;
    uint64_t m2df;
    uint32_t m2dn;
    uint64_t m2tf;
    uint32_t m2tn;
    uint64_t cldf;
    uint32_t cldn;
    uint64_t cltf;
    uint32_t cltn;
    stfs_snapshot_id_t snap_id = 0u;
    stfs_meta_snapshot_result_t sres;
    stfs_meta_clone_result_t cres;
    stfs_subvol_id_t clone_id = 0u;
    uint32_t refs = 0u;
    static const char pat[] = "STFS v4 chunk handoff test line 0123456789 ABCDEFGHIJKLMNOPQRSTUVWXYZ\n";

    if (image == NULL) { printf("alloc failed\n"); return 2; }
    src = (uint8_t *)malloc(fsz);
    readbuf = (uint8_t *)malloc(fsz);
    p1buf = (uint8_t *)malloc(p1sz);
    p2buf = (uint8_t *)malloc(p2sz);
    dcap = stfs_cw_data_bytes_max(fsz);
    tcap = stfs_cw_table_bytes_needed(fsz, 4u);
    g_dcap = dcap;
    g_tcap = tcap;
    g_dbuf = (uint8_t *)malloc(dcap);
    g_tbuf = (uint8_t *)malloc(tcap);
    g_scr = (uint8_t *)malloc(STFS_CW_SCRATCH_BYTES);
    g_pbuf = (uint8_t *)malloc(STFS_CW_PAGE_BYTES);
    g_lz4ws = malloc(STFS_LZ4_WORKSPACE_BYTES);
    if (src == NULL || readbuf == NULL || p1buf == NULL || p2buf == NULL ||
        g_dbuf == NULL || g_tbuf == NULL || g_scr == NULL || g_pbuf == NULL || g_lz4ws == NULL) {
        printf("alloc failed\n"); return 2;
    }
    for (i = 0u; i < fsz; i++) { src[i] = (uint8_t)pat[i % (uint32_t)(sizeof(pat) - 1u)]; }
    for (i = 0u; i < p1sz; i++) { p1buf[i] = (uint8_t)('A' + (i % 26u)); }
    for (i = 0u; i < p2sz; i++) { p2buf[i] = (uint8_t)('a' + (i % 26u)); }

    lv_share(&a, image);
    lv_bind(&a);
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = LV_CLUSTER_SIZE;
    req.root_log_cluster = 40u;
    req.checkpoint_cluster = 41u;
    req.crossfile_start_cluster = 100u;
    req.crossfile_clusters = 64u;
    for (i = 0u; i < 16u; i++) { req.uuid[i] = (uint8_t)(0x40u + i); req.fs_type_guid[i] = (uint8_t)(0xC0u + i); }
    memcpy(req.label, "COMPRESS", sizeof("COMPRESS"));
    rc = stfs_meta_ledger_format(&a.mctx, &req, NULL);
    LV_CHECK(rc == STFS_OK, "格式化成功");
    rc = lv_open(&a, STFS_META_OPEN_INIT_TABLES, 0x1111222233334444ull);
    LV_CHECK(rc == STFS_OK, "挂载成功");
    vol = (stfs_handle_t)(uintptr_t)&a.mctx;
    stfs_meta_slots_attach(&a.mctx, slots, 8u);

    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = vol;
    fo.component = "comp1";
    fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    rc = stfs_meta_file_open(vol, &fo, &fh, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "建文件 comp1");
    /* ★task-252：写触发自动入队 —— 成功写 64 KiB（0..65536）应把覆盖的 16 个 4 KiB 页推入待压队列。 */
    (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u);
    rc = write_range(vol, fh, 0u, fsz, src, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == (uint64_t)fsz, "写 64 KiB");
    {
        uint32_t qp = stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u);
        LV_CHECK(qp == 16u, "写 64 KiB 自动入队 16 页（4 KiB/页）");
    }

    LV_CHECK(make_approval(src, fsz, &ap, &creq, &cio) == 1, "预压缩取源哈希（chunk_write/K=4）");

    /* ① 未批准（approved=0）⇒ NOT_SUPPORTED，文件原样。 */
    {
        stfs_meta_compress_req_t bad = creq;

        bad.approved = 0u;
        rc = stfs_meta_file_compress_handoff(vol, fh, &bad, &cio, &cout);
        LV_CHECK(rc == STFS_ERR_NOT_SUPPORTED, "① 未批准 ⇒ NOT_SUPPORTED");
    }
    /* ② 批准后移交 ⇒ 提交 map3。 */
    memset(&cout, 0, sizeof(cout));
    cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, fh, &creq, &cio, &cout);
    if (rc != STFS_OK) { extern const char *stfs_debug_site; printf("  handoff rc=%d status=%u site=%s\n", (int)rc, (unsigned)cout.status, stfs_debug_site); }
    LV_CHECK(rc == STFS_OK, "② 批准后移交成功");
    LV_CHECK(cout.status == 0u, "② status=0 已提交 map3");
    LV_CHECK(cout.data_clusters > 0u && cout.data_clusters < 16u, "② 数据簇真的省了");

    /* ③ 读回逐字节一致（整段 / 非对齐跨页 / 尾段）。 */
    memset(readbuf, 0, fsz);
    rc = read_range(vol, fh, 0u, fsz, readbuf, &got);
    LV_CHECK(rc == STFS_OK, "③ map3 整段读 OK");
    LV_CHECK(got == (uint64_t)fsz, "③ 读回长度");
    LV_CHECK(memcmp(readbuf, src, fsz) == 0, "③ 读回内容逐字节一致");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, fh, 5000u, 300u, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == 300u && memcmp(readbuf, src + 5000u, 300u) == 0,
             "③ 非对齐跨页读一致");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, fh, fsz - 100u, 100u, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == 100u && memcmp(readbuf, src + fsz - 100u, 100u) == 0,
             "③ 尾段读一致");

    /* 新头形制：map_version=3 / map_blk=CKI4 表首簇 / first_blk=0 / block_count=chunk 数。 */
    LV_CHECK(read_head(vol, fh, &h2) == STFS_OK, "③ 读新头");
    LV_CHECK(h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK, "③ map_version == 3");
    LV_CHECK(h2.map_blk == cout.table_first_cluster, "③ map_blk = CKI4 表首簇");
    LV_CHECK(h2.first_blk == 0u && h2.block_count == 4u, "③ first_blk=0 / block_count=chunk 数");

    d0_first = cout.data_first_cluster;
    d0_n = cout.data_clusters;
    t0_first = cout.table_first_cluster;
    t0_n = cout.table_clusters;

    /* ④ map3 截断（20000 B，布局 B）：成功、内容一致、旧 map3 段释放。 */
    lv_free_reset();
    rc = stfs_meta_file_truncate(vol, fh, 20000u, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "④ map3 截断 20000（布局 B）OK");
    cur = 20000u;
    memset(readbuf, 0, fsz);
    rc = read_range(vol, fh, 0u, (uint32_t)cur, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == cur && memcmp(readbuf, src, (size_t)cur) == 0,
             "④ 截断后读回逐字节一致");
    LV_CHECK(read_head(vol, fh, &h2) == STFS_OK, "④ 读截断后新头");
    LV_CHECK(h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK && h2.map_blk != 0u &&
             h2.first_blk != 0u && h2.block_count == 5u,
             "④ 新头为 BLOCK（map_blk/first_blk 非 0，5 块）");
    LV_CHECK(lv_freed_has((stfs_cluster_t)d0_first, d0_n) &&
             lv_freed_has((stfs_cluster_t)t0_first, t0_n),
             "④ 旧 map3 的 data/table 段均已释放（逐段观测）");

    /* ⑤ 再移交（20000 B）→ map3；extent_query 的压缩页语义（每逻辑页一段）。 */
    LV_CHECK(make_approval(src, (uint32_t)cur, &ap, &creq, &cio) == 1, "⑤ 源哈希/批准封口（20000 B）");
    memset(&cout, 0, sizeof(cout));
    cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, fh, &creq, &cio, &cout);
    LV_CHECK(rc == STFS_OK && cout.status == 0u, "⑤ 20000 B 再移交 map3 成功");
    LV_CHECK(read_head(vol, fh, &h2) == STFS_OK, "⑤ 读 map3 头");
    LV_CHECK(h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK &&
             h2.map_blk == cout.table_first_cluster && h2.first_blk == 0u && h2.block_count == 2u,
             "⑤ 头形制：map3 / 2 个 chunk（5 页，K=4）");
    d1_first = cout.data_first_cluster;
    d1_n = cout.data_clusters;
    t1_first = cout.table_first_cluster;
    t1_n = cout.table_clusters;
    e_data_first = cout.data_first_cluster;
    e_data_n = cout.data_clusters;

    memset(&eq, 0, sizeof(eq));
    eq.struct_size = (uint32_t)sizeof(eq);
    eq.flags = 0u;
    eq.file = fh;
    eq.start_offset = 0u;
    eq.max_entries = 16u;
    eq.entries = exts;
    memset(exts, 0, sizeof(exts));
    memset(&eqr, 0, sizeof(eqr));
    eqr.struct_size = (uint32_t)sizeof(eqr);
    rc = stfs_meta_file_extent_query(vol, &eq, &eqr);
    LV_CHECK(rc == STFS_OK, "⑤ map3 extent_query OK");
    LV_CHECK(eqr.entry_count == 5u, "⑤ extent 页数 = ceil(20000/4096) = 5");
    LV_CHECK(eqr.next_offset == 0u, "⑤ 一次取完 ⇒ next_offset = 0");
    {
        uint64_t sum = 0u;
        int okcov = 1;
        int okclu = 1;

        for (i = 0u; i < eqr.entry_count; i++) {
            uint64_t want_off = (uint64_t)i * 4096u;
            uint64_t want_len = (i + 1u < 5u) ? 4096u : (20000u - 16384u);

            if (exts[i].flags != (uint32_t)STFS_EXTENT_DATA || exts[i].file_offset != want_off ||
                exts[i].byte_length != want_len) { okcov = 0; }
            if (exts[i].cluster_count < 1u ||
                exts[i].first_cluster < e_data_first ||
                exts[i].first_cluster + exts[i].cluster_count >
                    e_data_first + (uint64_t)e_data_n) { okclu = 0; }
            sum += exts[i].byte_length;
        }
        LV_CHECK(okcov && sum == 20000u, "⑤ extent 覆盖逻辑页（byte_length=4096/尾页3616，和=20000）");
        LV_CHECK(okclu, "⑤ extent 每段 1..K 簇且落在 data run 内");
    }
    memset(&eq, 0, sizeof(eq));
    eq.struct_size = (uint32_t)sizeof(eq);
    eq.file = fh; eq.start_offset = 0u; eq.max_entries = 2u; eq.entries = exts;
    memset(exts, 0, sizeof(exts));
    rc = stfs_meta_file_extent_query(vol, &eq, &eqr);
    LV_CHECK(rc == STFS_OK && eqr.entry_count == 2u && eqr.next_offset == 8192u &&
             exts[0].file_offset == 0u && exts[1].file_offset == 4096u,
             "⑤ extent 分页：max=2 ⇒ 2 段、next_offset=8192");
    eq.start_offset = eqr.next_offset;
    memset(exts, 0, sizeof(exts));
    rc = stfs_meta_file_extent_query(vol, &eq, &eqr);
    LV_CHECK(rc == STFS_OK && eqr.entry_count == 2u && eqr.next_offset == 16384u &&
             exts[0].file_offset == 8192u && exts[1].file_offset == 12288u,
             "⑤ extent 分页续读：下一页 8192/12288、next_offset=16384");
    eq.start_offset = eqr.next_offset;
    memset(exts, 0, sizeof(exts));
    rc = stfs_meta_file_extent_query(vol, &eq, &eqr);
    LV_CHECK(rc == STFS_OK && eqr.entry_count == 1u && eqr.next_offset == 0u &&
             exts[0].file_offset == 16384u && exts[0].byte_length == 3616u,
             "⑤ extent 分页尾页：1 段 16384/3616、next_offset=0");
    eq.start_offset = 5000u;
    eq.max_entries = 16u;
    memset(exts, 0, sizeof(exts));
    rc = stfs_meta_file_extent_query(vol, &eq, &eqr);
    LV_CHECK(rc == STFS_OK && eqr.entry_count == 4u && exts[0].file_offset == 4096u &&
             eqr.next_offset == 0u,
             "⑤ extent start_offset=5000（页中）⇒ 从页 1 起 4 段");
    eq.start_offset = 20001u;
    rc = stfs_meta_file_extent_query(vol, &eq, &eqr);
    LV_CHECK(rc == STFS_OK && eqr.entry_count == 0u && eqr.next_offset == 0u,
             "⑤ extent start_offset > size ⇒ 0 段");

    /* ⑥ map3 改写（5000..5300 跨页覆盖，布局 B）：成功、内容一致、旧 map3 段释放。 */
    for (i = 0u; i < 300u; i++) { wbuf[i] = (uint8_t)(src[5000u + i] ^ 0x5Au); }
    memcpy(src + 5000u, wbuf, 300u);
    lv_free_reset();
    rc = write_range(vol, fh, 5000u, 300u, wbuf, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == 300u, "⑥ map3 改写（5000..5300，跨页）OK");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, fh, 0u, (uint32_t)cur, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == cur && memcmp(readbuf, src, (size_t)cur) == 0,
             "⑥ 改写后读回逐字节一致");
    LV_CHECK(read_head(vol, fh, &h2) == STFS_OK, "⑥ 读改写后新头");
    LV_CHECK(h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK && h2.map_blk != 0u &&
             h2.first_blk != 0u && h2.block_count == 5u,
             "⑥ 新头为 BLOCK（5 块）");
    LV_CHECK(lv_freed_has((stfs_cluster_t)d1_first, d1_n) &&
             lv_freed_has((stfs_cluster_t)t1_first, t1_n),
             "⑥ 旧 map3 的 data/table 段均已释放（逐段观测）");

    /* ⑦ PACK 成员移交 map3（task-236a 放行）：源是 PACK 成员，提交后经 5-α 撤出重建。 */
    rc = stfs_meta_dir_create(vol, vol, "pd", 0u, 0u, &dh, NULL);
    LV_CHECK(rc == STFS_OK, "⑦ 建目录 pd");
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = dh;
    fo.component = "p1";
    fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    rc = stfs_meta_file_open(vol, &fo, &p1, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "⑦ 建文件 pd/p1");
    rc = write_range(vol, p1, 0u, p1sz, p1buf, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == p1sz, "⑦ 写 p1（5000 B）");
    fo.component = "p2";
    rc = stfs_meta_file_open(vol, &fo, &p2, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "⑦ 建文件 pd/p2");
    rc = write_range(vol, p2, 0u, p2sz, p2buf, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == p2sz, "⑦ 写 p2（6000 B）");

    dslot = stfs_meta_slot_of(dh, vol);
    LV_CHECK(dslot != NULL, "⑦ 取目录 pd 主体");
    dsubj = dslot->subject;
    pk_n = 0u;
    rc = stfs_meta_pack_absorb(vol, &dsubj, a.pack_img,
                               (uint32_t)STFS_META_PACK_SPACE_BYTES(LV_CLUSTER_SIZE - 8u), 0u, &pk_n);
    LV_CHECK(rc == STFS_OK && pk_n == 2u, "⑦ 收纳进 pack（2 个成员）");
    LV_CHECK(read_head(vol, p1, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK &&
             h2.map_blk == 0u && h2.first_blk != 0u, "⑦ p1 变为 PACK 成员档");
    old_pack = h2.first_blk;

    LV_CHECK(make_approval(p1buf, p1sz, &ap, &creq, &cio) == 1, "⑦ p1 源哈希/批准封口");
    cool0 = g_cool_calls;
    memset(&cout, 0, sizeof(cout));
    cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, p1, &creq, &cio, &cout);
    if (rc != STFS_OK) { extern const char *stfs_debug_site; printf("  pack-handoff rc=%d status=%u site=%s\n", (int)rc, (unsigned)cout.status, stfs_debug_site); }
    LV_CHECK(rc == STFS_OK && cout.status == 0u, "⑦ PACK 成员移交 map3 成功");
    LV_CHECK(read_head(vol, p1, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK &&
             h2.map_blk == cout.table_first_cluster && h2.first_blk == 0u,
             "⑦ p1 新头为 map3（map_blk=表首簇 / first_blk=0）");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, p1, 0u, p1sz, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == p1sz && memcmp(readbuf, p1buf, p1sz) == 0,
             "⑦ p1（原 PACK 成员）map3 读回逐字节一致");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, p2, 0u, p2sz, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == p2sz && memcmp(readbuf, p2buf, p2sz) == 0,
             "⑦ 邻居 p2 内容原样（撤出重建未伤邻居）");
    LV_CHECK(read_head(vol, p2, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_BLOCK &&
             h2.map_blk != 0u && h2.first_blk != 0u,
             "⑦ 邻居 p2 已解散成 BLOCK（1 人包不留）");
    LV_CHECK(g_cool_calls == cool0 + 1u && g_cool_last_cluster == old_pack &&
             g_cool_last_count == (uint32_t)STFS_META_PACK_CLUSTERS &&
             g_cool_last_kind == (uint32_t)STFS_META_RELEASE_KIND_DEAD_PACK,
             "⑦ 旧包整段经 host.release_cooled 归还（32 簇 / DEAD_PACK）");
    td_first = cout.data_first_cluster;
    td_n = cout.data_clusters;
    tt_first = cout.table_first_cluster;
    tt_n = cout.table_clusters;
    /* 判据：已是 map3 再移交 ⇒ 如实拒（本入口不做就地重压）。 */
    rc = stfs_meta_file_compress_handoff(vol, p1, &creq, &cio, &cout);
    LV_CHECK(rc == STFS_ERR_NOT_SUPPORTED, "⑦ 已是 map3 再移交 ⇒ NOT_SUPPORTED（CHUNK 源拒）");

    /* ⑧ p1（map3，5000 B）截断到 1000（布局 A：载荷内单块）——旧 map3 段释放。 */
    {
        lv_free_reset();
        rc = stfs_meta_file_truncate(vol, p1, 1000u, NULL, NULL);
        LV_CHECK(rc == STFS_OK, "⑧ map3 截断到 1000（布局 A）OK");
        memset(readbuf, 0, fsz);
        rc = read_range(vol, p1, 0u, 1000u, readbuf, &got);
        LV_CHECK(rc == STFS_OK && got == 1000u && memcmp(readbuf, p1buf, 1000u) == 0,
                 "⑧ 布局 A 截断后读回一致");
        LV_CHECK(read_head(vol, p1, &h2) == STFS_OK &&
                 h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_NONE &&
                 h2.map_blk == 0u && h2.first_blk == 0u && h2.block_count == 1u,
                 "⑧ 新头为载荷内单块（map_version=0 / first_blk=0）");
        LV_CHECK(lv_freed_has((stfs_cluster_t)td_first, td_n) &&
                 lv_freed_has((stfs_cluster_t)tt_first, tt_n),
                 "⑧ 旧 map3 的 data/table 段均已释放");
    }

    /* ⑩ map3 的 pack 收纳（task-245）：先关掉 ⑦/⑧ 的句柄，腾出槽位。 */
    LV_CHECK(stfs_meta_file_close(p1) == STFS_OK, "关句柄 p1");
    p1 = STFS_HANDLE_INVALID;
    LV_CHECK(stfs_meta_file_close(p2) == STFS_OK, "关句柄 p2");
    p2 = STFS_HANDLE_INVALID;
    LV_CHECK(stfs_meta_dir_close(vol, dh) == STFS_OK, "关目录句柄 pd");
    dh = STFS_HANDLE_INVALID;

    rc = stfs_meta_dir_create(vol, vol, "pm", 0u, 0u, &pmd, NULL);
    LV_CHECK(rc == STFS_OK, "⑩ 建目录 pm");
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = pmd;
    fo.component = "pm1";
    fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    rc = stfs_meta_file_open(vol, &fo, &pm1, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "⑩ 建文件 pm/pm1");
    rc = write_range(vol, pm1, 0u, p1sz, p1buf, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == p1sz, "⑩ 写 pm1（5000 B）");
    fo.component = "pm2";
    rc = stfs_meta_file_open(vol, &fo, &pm2, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "⑩ 建文件 pm/pm2");
    rc = write_range(vol, pm2, 0u, p2sz, p2buf, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == p2sz, "⑩ 写 pm2（6000 B）");
    /* 两个都先移交成 map3，再收纳进 pack */
    LV_CHECK(make_approval(p1buf, p1sz, &ap, &creq, &cio) == 1, "⑩ pm1 源哈希/批准封口");
    memset(&cout, 0, sizeof(cout));
    cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, pm1, &creq, &cio, &cout);
    LV_CHECK(rc == STFS_OK && cout.status == 0u, "⑩ pm1 移交 map3 成功");
    m1df = cout.data_first_cluster; m1dn = cout.data_clusters;
    m1tf = cout.table_first_cluster; m1tn = cout.table_clusters;
    LV_CHECK(read_head(vol, pm1, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK, "⑩ pm1 为 map3 头");
    LV_CHECK(make_approval(p2buf, p2sz, &ap, &creq, &cio) == 1, "⑩ pm2 源哈希/批准封口");
    memset(&cout, 0, sizeof(cout));
    cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, pm2, &creq, &cio, &cout);
    LV_CHECK(rc == STFS_OK && cout.status == 0u, "⑩ pm2 移交 map3 成功");
    m2df = cout.data_first_cluster; m2dn = cout.data_clusters;
    m2tf = cout.table_first_cluster; m2tn = cout.table_clusters;
    LV_CHECK(read_head(vol, pm2, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK, "⑩ pm2 为 map3 头");

    dslot = stfs_meta_slot_of(pmd, vol);
    LV_CHECK(dslot != NULL, "⑩ 取目录 pm 主体");
    dsubj = dslot->subject;
    lv_free_reset();
    pk_n = 0u;
    rc = stfs_meta_pack_absorb(vol, &dsubj, a.pack_img,
                               (uint32_t)STFS_META_PACK_SPACE_BYTES(LV_CLUSTER_SIZE - 8u), 0u, &pk_n);
    LV_CHECK(rc == STFS_OK && pk_n == 2u, "⑩ 收纳两个 map3 成员进 pack");
    LV_CHECK(read_head(vol, pm1, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK &&
             h2.map_blk == 0u && h2.first_blk != 0u, "⑩ pm1 变为 PACK 成员档");
    old_pack = h2.first_blk;
    LV_CHECK(read_head(vol, pm2, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK &&
             h2.map_blk == 0u && h2.first_blk == old_pack, "⑩ pm2 与 pm1 指向同一 pack");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, pm1, 0u, p1sz, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == p1sz && memcmp(readbuf, p1buf, p1sz) == 0,
             "⑩ pm1（map3→PACK 成员）读回逐字节一致");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, pm2, 0u, p2sz, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == p2sz && memcmp(readbuf, p2buf, p2sz) == 0,
             "⑩ pm2（map3→PACK 成员）读回逐字节一致");
    LV_CHECK(lv_freed_has((stfs_cluster_t)m1df, m1dn) && lv_freed_has((stfs_cluster_t)m1tf, m1tn) &&
             lv_freed_has((stfs_cluster_t)m2df, m2dn) && lv_freed_has((stfs_cluster_t)m2tf, m2tn),
             "⑩ 两个 map3 的旧 data/table 段均已释放（逐段观测）");
    LV_CHECK(stfs_meta_file_close(pm1) == STFS_OK, "关句柄 pm1");
    pm1 = STFS_HANDLE_INVALID;
    LV_CHECK(stfs_meta_file_close(pm2) == STFS_OK, "关句柄 pm2");
    pm2 = STFS_HANDLE_INVALID;
    LV_CHECK(stfs_meta_dir_close(vol, pmd) == STFS_OK, "关目录句柄 pm");
    pmd = STFS_HANDLE_INVALID;
    /* 关句柄的自动收纳（pack_scratch 非 NULL）会把根目录里的 cl1/comp1 顺手收进 pack ⇒
     * 后续 clone/损坏用例改走显式操作；这里摘掉自动收纳缓冲（本卡已显式验过 map3 收纳）。 */
    a.mctx.pack_scratch = NULL;
    a.mctx.pack_scratch_bytes = 0u;

    /* ⑪ map3 的 clone：快照 + COW 克隆都要把 map3 的 data/table 段 retain 一条边。 */
    rc = stfs_meta_refcount_attach(&a.mctx, refc_entries, 1024u);
    LV_CHECK(rc == STFS_OK, "⑪ 启用引用计数（挂载期入口）");
    LV_CHECK(stfs_meta_refcount_enabled(&a.mctx) == 1u, "⑪ 引用计数开关已开");
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = vol;
    fo.component = "cl1";
    fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    rc = stfs_meta_file_open(vol, &fo, &cl1, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "⑪ 建文件 cl1");
    rc = write_range(vol, cl1, 0u, (uint32_t)cur, src, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == cur, "⑪ 写 cl1（20000 B）");
    LV_CHECK(make_approval(src, (uint32_t)cur, &ap, &creq, &cio) == 1, "⑪ cl1 源哈希/批准封口");
    memset(&cout, 0, sizeof(cout));
    cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, cl1, &creq, &cio, &cout);
    if (rc != STFS_OK) { extern const char *stfs_debug_site; printf("  clone-map3 handoff rc=%d status=%u site=%s\n", (int)rc, (unsigned)cout.status, stfs_debug_site); }
    LV_CHECK(rc == STFS_OK && cout.status == 0u, "⑪ cl1 移交 map3 成功");
    cldf = cout.data_first_cluster; cldn = cout.data_clusters;
    cltf = cout.table_first_cluster; cltn = cout.table_clusters;
    LV_CHECK(read_head(vol, cl1, &h2) == STFS_OK &&
             h2.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK &&
             h2.map_blk == cltf && h2.first_blk == 0u, "⑪ cl1 为 map3 头（map_blk=表首簇）");
    LV_CHECK(stfs_meta_refc_query(&stfs_meta_ctx_i(&a.mctx)->refcount, (stfs_cluster_t)cldf, cldn, &refs) ==
                 STFS_META_REFC_OK && refs == 1u,
             "⑪ cl1 map3 data 段初始 refs=1（活体一条边）");
    LV_CHECK(stfs_meta_refc_query(&stfs_meta_ctx_i(&a.mctx)->refcount, (stfs_cluster_t)cltf, cltn, &refs) ==
                 STFS_META_REFC_OK && refs == 1u,
             "⑪ cl1 map3 table 段初始 refs=1（活体一条边）");
    lv_free_reset();
    rc = stfs_meta_snapshot_create(vol, "snapm", 0u, 0u, 0u, &snap_id, &sres);
    LV_CHECK(rc == STFS_OK && snap_id != 0u, "⑪ 建快照成功");
    LV_CHECK(stfs_meta_refc_query(&stfs_meta_ctx_i(&a.mctx)->refcount, (stfs_cluster_t)cldf, cldn, &refs) ==
                 STFS_META_REFC_OK && refs == 2u,
             "⑪ 快照 pin map3 data 段（refs=2；walker 报 CHUNK 段）");
    LV_CHECK(stfs_meta_refc_query(&stfs_meta_ctx_i(&a.mctx)->refcount, (stfs_cluster_t)cltf, cltn, &refs) ==
                 STFS_META_REFC_OK && refs == 2u,
             "⑪ 快照 pin map3 table 段（refs=2；walker 报 CHUNK 段）");
    memset(&cres, 0, sizeof(cres));
    rc = stfs_meta_snapshot_clone(vol, snap_id, "clonem", (uint32_t)STFS_CLONE_COW, NULL, &cres);
    LV_CHECK(rc == STFS_OK && cres.copied_clusters == 0u, "⑪ COW 克隆成功（copied=0）");
    clone_id = cres.subvol;
    LV_CHECK(stfs_meta_refc_query(&stfs_meta_ctx_i(&a.mctx)->refcount, (stfs_cluster_t)cldf, cldn, &refs) ==
                 STFS_META_REFC_OK && refs == 3u,
             "⑪ COW 克隆再 pin map3 data 段（refs=3）");
    LV_CHECK(stfs_meta_refc_query(&stfs_meta_ctx_i(&a.mctx)->refcount, (stfs_cluster_t)cltf, cltn, &refs) ==
                 STFS_META_REFC_OK && refs == 3u,
             "⑪ COW 克隆再 pin map3 table 段（refs=3）");
    /* 活体改写（map3→BLOCK）：只减活边，旧 map3 段被快照+克隆 pin 住 ⇒ 不释放。 */
    lv_free_reset();
    rc = write_range(vol, cl1, 0u, 10u, src, &fwritten);
    LV_CHECK(rc == STFS_OK && fwritten == 10u, "⑪ 活体改写 cl1（map3→BLOCK）OK");
    LV_CHECK(stfs_meta_refc_query(&stfs_meta_ctx_i(&a.mctx)->refcount, (stfs_cluster_t)cldf, cldn, &refs) ==
                 STFS_META_REFC_OK && refs == 2u,
             "⑪ 活体改写后旧 map3 data 段 refs=2（快照+克隆仍持有）");
    LV_CHECK(stfs_meta_refc_query(&stfs_meta_ctx_i(&a.mctx)->refcount, (stfs_cluster_t)cltf, cltn, &refs) ==
                 STFS_META_REFC_OK && refs == 2u,
             "⑪ 活体改写后旧 map3 table 段 refs=2（快照+克隆仍持有）");
    LV_CHECK(!lv_freed_has((stfs_cluster_t)cldf, cldn) && !lv_freed_has((stfs_cluster_t)cltf, cltn),
             "⑪ 旧 map3 段未被释放（快照+克隆 pin 住；活边只减计数）");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, cl1, 0u, (uint32_t)cur, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == cur && memcmp(readbuf, src, (size_t)cur) == 0,
             "⑪ 活体改写后 cl1 内容仍一致");
    rc = stfs_meta_subvol_destroy(vol, clone_id);
    LV_CHECK(rc == STFS_OK, "⑪ 销毁 COW 克隆");
    LV_CHECK(stfs_meta_refc_query(&stfs_meta_ctx_i(&a.mctx)->refcount, (stfs_cluster_t)cldf, cldn, &refs) ==
                 STFS_META_REFC_OK && refs == 1u,
             "⑪ 销毁克隆后旧 data 段 refs=1（仅快照）");
    LV_CHECK(!lv_freed_has((stfs_cluster_t)cldf, cldn) && !lv_freed_has((stfs_cluster_t)cltf, cltn),
             "⑪ 销毁克隆不释放旧 map3 段（快照仍持有）");
    rc = stfs_meta_snapshot_destroy(vol, snap_id);
    LV_CHECK(rc == STFS_OK, "⑪ 销毁快照");
    LV_CHECK(lv_freed_has((stfs_cluster_t)cldf, cldn) && lv_freed_has((stfs_cluster_t)cltf, cltn),
             "⑪ 销毁快照后旧 map3 data/table 段才真释放（refs→0）");
    LV_CHECK(stfs_meta_refcount_check(&a.mctx) == STFS_OK &&
             stfs_meta_ctx_i(&a.mctx)->refcount.n_underflow == 0u,
             "⑪ 引用计数表自检绿 / 无双释放（UNDERFLOW=0）");
    LV_CHECK(stfs_meta_file_close(cl1) == STFS_OK, "关句柄 cl1");
    cl1 = STFS_HANDLE_INVALID;
    stfs_meta_refcount_disable(&a.mctx);
    LV_CHECK(stfs_meta_refcount_enabled(&a.mctx) == 0u, "⑪ 关闭引用计数（后续重挂用例走原路径）");

    /* ⑨ 重挂载 + 表损坏：comp1（20000 B，BLOCK）再移交成 map3，重挂读回，表改一字节 ⇒ 读与 extent 都拒。 */
    LV_CHECK(make_approval(src, (uint32_t)cur, &ap, &creq, &cio) == 1, "⑨ 源哈希/批准封口（20000 B）");
    memset(&cout, 0, sizeof(cout));
    cout.struct_size = (uint32_t)sizeof(cout);
    rc = stfs_meta_file_compress_handoff(vol, fh, &creq, &cio, &cout);
    LV_CHECK(rc == STFS_OK && cout.status == 0u, "⑨ comp1 再移交 map3（待重挂/损坏用例）");
    LV_CHECK(stfs_meta_file_close(fh) == STFS_OK, "关句柄");
    fh = STFS_HANDLE_INVALID;

    stfs_meta_slots_attach(&a.mctx, NULL, 0u);
    lv_close(&a);
    rc = lv_open(&a, 0u, 0x1111222233334444ull);
    LV_CHECK(rc == STFS_OK, "⑨ 重挂载");
    a.mctx.pack_scratch = NULL;   /* 重挂后仍关自动收纳：损坏表用例不让 close 去试着收纳 */
    a.mctx.pack_scratch_bytes = 0u;
    stfs_meta_slots_attach(&a.mctx, slots, 8u);
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = vol;
    fo.component = "comp1";
    fo.flags = 0u;
    rc = stfs_meta_file_open(vol, &fo, &fh2, NULL, NULL);
    LV_CHECK(rc == STFS_OK, "⑨ 重挂后开 comp1");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, fh2, 0u, (uint32_t)cur, readbuf, &got);
    LV_CHECK(rc == STFS_OK && got == cur && memcmp(readbuf, src, (size_t)cur) == 0,
             "⑨ 重挂后 map3 读回一致");
    {
        stfs_st_io_options_t sio;
        stfs_st_io_result_t sres;
        uint8_t one = 0u;

        printf("  table_first=%llu data_first=%llu data_clusters=%u\n",
               (unsigned long long)cout.table_first_cluster, (unsigned long long)cout.data_first_cluster,
               (unsigned)cout.data_clusters);
        memset(&sio, 0, sizeof(sio));
        sio.struct_size = (uint32_t)sizeof(sio);
        sio.verify = 0u;
        sio.purpose = (uint32_t)STFS_ST_PURPOSE_NORMAL;
        sio.offset = cout.table_first_cluster * 4088ull + 40u;   /* 载荷空间：表描述符区一字节 */
        sio.length = 1u;
        sio.buf = &one;
        sio.buf_len = 1u;
        memset(&sres, 0, sizeof(sres));
        sres.struct_size = (uint32_t)sizeof(sres);
        rc = stfs_st_read(a.mctx.storage_handle, &sio, &sres);
        LV_CHECK(rc == STFS_OK, "⑨ 读表字节（30 层）");
        one = (uint8_t)(one ^ 0xFFu);
        rc = stfs_st_write(a.mctx.storage_handle, &sio, &sres);
        LV_CHECK(rc == STFS_OK, "⑨ 改表字节（30 层重封簇头 CRC）");
    }
    memset(&eq, 0, sizeof(eq));
    eq.struct_size = (uint32_t)sizeof(eq);
    eq.file = fh2; eq.start_offset = 0u; eq.max_entries = 16u; eq.entries = exts;
    rc = stfs_meta_file_extent_query(vol, &eq, &eqr);
    LV_CHECK(rc != STFS_OK, "⑨ 表被改一字节 ⇒ extent_query 拒绝（!= OK）");
    memset(readbuf, 0, fsz);
    rc = read_range(vol, fh2, 0u, (uint32_t)cur, readbuf, &got);
    printf("  after-corrupt read rc=%d bytes=%llu\n", (int)rc, (unsigned long long)got);
    LV_CHECK(rc != STFS_OK, "⑨ 表被改一字节（整表 CRC 不配）⇒ 读拒绝（!= OK）");

    LV_CHECK(stfs_meta_file_close(fh2) == STFS_OK, "关句柄 2");
    stfs_meta_slots_attach(&a.mctx, NULL, 0u);
    lv_close(&a);
    lv_free(&a);
    /* H-33⑦（task-25）：map3/compress handoff 组内 defer/回滚/表满 + snapshot+group 动态用例。 */
    test_compress_group_cases();
    free(image); free(src); free(readbuf); free(p1buf); free(p2buf);
    free(g_dbuf); free(g_tbuf); free(g_scr); free(g_pbuf); free(g_lz4ws);

    printf("compress: %d 检查 / %d 失败\n", g_checks, g_fails);
    return (g_fails == 0) ? 0 : 1;
}
